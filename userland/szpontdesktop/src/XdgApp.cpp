#include "XdgApp.hpp"
#include "NanoCompletion.hpp"
#include "AutostartSchedule.hpp"
#include "OpenPositionBatch.hpp"
#include "AssociationJournal.hpp"
#include "LegacyText.hpp"
#include <SzpontSession/session_settings.h>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <algorithm>
#include <cctype>
#include <climits>
#include <strings.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <locale.h>
#include <memory>
#include <pthread.h>
#include <set>
#include <signal.h>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <SzpontSession/active_profile.h>
#undef Status // Xlib macro conflicts with the association journal's Status alias.

namespace SzpontDesktop {

static pthread_mutex_t collation_mutex = PTHREAD_MUTEX_INITIALIZER;

XdgNameOrder::XdgNameOrder() {
    pthread_mutex_lock(&collation_mutex);
    // DesktopSession applies the profile between catalog scans. Avoid writing
    // libc's locale table from the worker when it is already initialized.
    // Standalone consumers may only have initialized LC_CTYPE for X11.
    const char *requested = getenv("LC_ALL");
    if (!requested || !*requested) requested = getenv("LC_COLLATE");
    if (!requested || !*requested) requested = getenv("LANG");
    if (!requested || !*requested || !strcmp(requested, "POSIX")) requested = "C";
    if (strcmp(locale(), requested) && !setlocale(LC_COLLATE, requested))
        setlocale(LC_COLLATE, "C");
}

XdgNameOrder::~XdgNameOrder() {
    pthread_mutex_unlock(&collation_mutex);
}

const char *XdgNameOrder::locale() const {
    return setlocale(LC_COLLATE, nullptr);
}

bool XdgNameOrder::operator()(const XdgApp &a, const XdgApp &b) const {
    int order = strcoll(a.name.c_str(), b.name.c_str());
    return order ? order < 0 : a.id < b.id;
}

static std::string trim(std::string text) {
    size_t start = text.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1);
}

static bool is_known_text_name(const std::string &name) {
    static const char *const names[] = {
        "README", "LICENSE", "passwd", "group", "hosts",
        "hostname", "os-release", "shrc", "profile", "environment",
        "sudoers", "issue", "fstab", "shells", "nsswitch.conf", "resolv.conf"
    };
    for (const char *n : names) {
        if (name == n) return true;
    }
    return false;
}

static unsigned be16(const unsigned char *p) {
    return (p[0] << 8) | p[1];
}

static unsigned le16(const unsigned char *p) {
    return p[0] | (p[1] << 8);
}

static unsigned le32(const unsigned char *p) {
    return le16(p) | (le16(p + 2) << 16);
}

static bool png_header(const unsigned char *p, size_t n) {
    if (n < 33 || memcmp(p, "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16) != 0) return false;
    for (size_t i : {16u, 20u}) {
        if (p[i] >= 128 || !(be16(p + i) || be16(p + i + 2))) return false;
    }
    if (p[26] || p[27] || p[28] > 1) return false;
    unsigned depth = p[24];
    switch (p[25]) {
        case 0: case 3:
            return depth == 1 || depth == 2 || depth == 4 || depth == 8 || (p[25] == 0 && depth == 16);
        case 2: case 4: case 6: return depth == 8 || depth == 16;
        default: return false;
    }
}

static bool jpeg_header(const unsigned char *p, size_t n, size_t file_size) {
    if (n < 4 || be16(p) != 0xffd8) return false;
    size_t pos = 2;
    bool identified = false;
    while (pos < n) {
        if (p[pos] != 0xff) return false;
        while (pos < n && p[pos] == 0xff) ++pos;
        if (n - pos < 3) break;
        unsigned marker = p[pos++];
        unsigned length = be16(p + pos);
        if (length < 2 || length > file_size - pos) return false;
        if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
            if (length < 11) return false;
            if (n - pos < 8) break;
            unsigned precision = p[pos + 2];
            return precision >= 2 && precision <= 16 && be16(p + pos + 3) && be16(p + pos + 5) &&
                   length == 8u + 3u * p[pos + 7];
        }
        if (marker == 0xe0 && length >= 16 && n - pos >= 7 && !memcmp(p + pos + 2, "JFIF\0", 5))
            identified = true;
        else if (marker == 0xe1 && length >= 16 && n - pos >= 8 && !memcmp(p + pos + 2, "Exif\0\0", 6))
            identified = true;
        else if (!(marker >= 0xe0 && marker <= 0xef) && marker != 0xfe && marker != 0xdb &&
                 marker != 0xc4 && marker != 0xdd && marker != 0xcc) return false;
        pos += length;
    }
    // Large metadata segments can place the frame header outside the sample.
    return identified && n < file_size && pos < file_size;
}

static bool bmp_header(const unsigned char *p, size_t n, size_t file_size) {
    if (n < 26 || p[0] != 'B' || p[1] != 'M') return false;
    unsigned size = le32(p + 2), pixels = le32(p + 10), dib = le32(p + 14);
    if (size > file_size || pixels >= size || pixels < 14 || dib > pixels - 14) return false;
    if (dib == 12) {
        unsigned bits = le16(p + 24);
        return le16(p + 18) && le16(p + 20) && le16(p + 22) == 1 &&
               (bits == 1 || bits == 4 || bits == 8 || bits == 24);
    }
    if (n < 30 || (dib != 40 && dib != 52 && dib != 56 && dib != 64 && dib != 108 && dib != 124)) return false;
    unsigned width = le32(p + 18), height = le32(p + 22), bits = le16(p + 28);
    return width && width <= 0x7fffffff && height && height != 0x80000000 && le16(p + 26) == 1 &&
           (bits == 1 || bits == 4 || bits == 8 || bits == 16 || bits == 24 || bits == 32);
}

static constexpr size_t probe_limit = 4096;

enum class Utf8Probe { Text, Control, Invalid };

static Utf8Probe utf8_text(const unsigned char *p, size_t n, size_t *consumed = nullptr) {
    size_t i = n >= 3 && !memcmp(p, "\xef\xbb\xbf", 3) ? 3 : 0;
    // Use up to three lookahead bytes only to finish the last sampled character.
    while (i < n && i < probe_limit) {
        unsigned c = p[i++];
        if (c < 0x80) {
            if (!Utf16::text_scalar(c)) return Utf8Probe::Control;
            continue;
        }
        if (c < 0xc2 || c > 0xf4) return Utf8Probe::Invalid;
        unsigned extra = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (n - i < extra) return Utf8Probe::Invalid;
        unsigned code = c & (0x3f >> extra);
        for (unsigned j = 0; j < extra; ++j) {
            if ((p[i] & 0xc0) != 0x80) return Utf8Probe::Invalid;
            code = (code << 6) | (p[i++] & 0x3f);
        }
        if ((extra == 2 && code < 0x800) || (extra == 3 && code < 0x10000) ||
            (code >= 0xd800 && code <= 0xdfff) || code > 0x10ffff) return Utf8Probe::Invalid;
        if (!Utf16::text_scalar(code)) return Utf8Probe::Control;
    }
    if (consumed) *consumed = i;
    return Utf8Probe::Text;
}

// Most arbitrary high bytes have a mapping. Require positive evidence of
// Polish text, and reject samples dominated by unrelated high bytes. Check
// each page independently: a byte cannot change interpretation mid-sample.
static bool polish_text(std::string_view sample, const LegacyText::CodePage &page) {
    constexpr std::u32string_view letters = U"ĄĆĘŁŃÓŚŹŻąćęłńóśźż";
    bool polish = false;
    size_t other = 0;
    for (unsigned char byte : sample) {
        auto c = page.decode(byte);
        if (!c) return false;
        if (c < 128) continue;
        if (letters.find(c) != letters.npos) polish = true;
        else ++other;
    }
    return polish && other * 2 < sample.size();
}

static int observed_error(int error) {
    return error == ENOENT || error == ENOTDIR ? EAGAIN : error;
}

// Check both in-place changes and replacement of the name while the fd was open.
static int verify_read(int fd, const std::string &path, const struct stat &opened, const file_version_t &before) {
    struct stat named{};
    file_version_t after{};
    if (stat(path.c_str(), &named)) return observed_error(errno);
    if (fversion(fd, &after)) return observed_error(errno);
    if (named.st_dev != opened.st_dev || named.st_ino != opened.st_ino || named.st_size != opened.st_size ||
        memcmp(&before, &after, sizeof(after))) return EAGAIN;
    return 0;
}

static constexpr char files_mime[] = "application/x-szpont-files0";
static constexpr char positions_mime[] = "application/x-szpont-positions0";

static std::string probe_document(const std::string &path, bool text_name, int &error, const char *manifest) {
    struct stat before{}, opened{};
    int rc;
    do rc = stat(path.c_str(), &before); while (rc < 0 && errno == EINTR);
    if (rc < 0) { error = errno; return {}; }
    if (S_ISDIR(before.st_mode)) return "inode/directory";
    if (!S_ISREG(before.st_mode)) return {};
    int fd;
    do fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY); while (fd < 0 && errno == EINTR);
    if (fd < 0) { error = observed_error(errno); return {}; }
    file_version_t version{};
    do rc = fstat(fd, &opened); while (rc < 0 && errno == EINTR);
    if (rc < 0 || fversion(fd, &version)) error = errno;
    else if (!S_ISREG(opened.st_mode) || opened.st_size != before.st_size ||
             opened.st_dev != before.st_dev || opened.st_ino != before.st_ino) error = EAGAIN;
    else if (opened.st_size < 0) error = EIO;
    // Allow a full NUL-terminated path after the binary positions header.
    constexpr auto header = DocumentLaunch::position_header;
    constexpr size_t positions_limit = header.size() + PATH_MAX;
    const bool positions = manifest && std::string_view(manifest) == positions_mime;
    unsigned char buf[std::max(probe_limit + 3, positions_limit)];
    const size_t limit = positions ? positions_limit : probe_limit + 3;
    size_t n = 0, size = static_cast<size_t>(opened.st_size);
    while (!error && n < limit) {
        ssize_t count = read(fd, buf + n, limit - n);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { error = errno; break; }
        if (!count) break;
        n += count;
    }
    if (!error) error = verify_read(fd, path, opened, version);
    if (!error && n != std::min(size, limit)) error = EIO;
    if (close(fd) && !error) error = errno;
    if (error) return {};
    std::string_view sample(reinterpret_cast<const char *>(buf), n);
    // Only the report importer validates records and COMPLETE before opening hits.
    if (manifest && std::string_view(manifest) == XdgRegistry::grep_report_mime)
        return sample.substr(0, XdgRegistry::grep_report_header.size()) == XdgRegistry::grep_report_header
                   ? manifest : std::string{};
    // The first path fits in the probe. Leave record and coordinate validation
    // to the importer; never dispatch a broken list as a plain text document.
    if (manifest) {
        if (positions && !sample.empty() && sample.front() == '\0') {
            if (sample.substr(0, header.size()) != header) return {};
            sample.remove_prefix(header.size());
        }
        const auto end = sample.find('\0');
        return end != sample.npos && end != 0 ? manifest : std::string{};
    }
    if (png_header(buf, n)) return "image/png";
    if (jpeg_header(buf, n, size)) return "image/jpeg";
    if (bmp_header(buf, n, size)) return "image/bmp";
    if (CalcWork::has_header(sample)) return XdgRegistry::calc_work_mime;
    if (sample.substr(0, XdgRegistry::settings_header.size()) == XdgRegistry::settings_header)
        return XdgRegistry::settings_mime;
    if (sample.substr(0, 4) == "\177ELF" || (sample.substr(0, 2) == "MZ" && n >= 64 && buf[2] < 32)) return {};
    if (n >= 8 && sample.substr(0, 5) == "%PDF-" && isdigit(buf[5]) && buf[6] == '.' && isdigit(buf[7]))
        return "application/pdf";
    if (n >= 13 && (sample.substr(0, 6) == "GIF87a" || sample.substr(0, 6) == "GIF89a")) return "image/gif";
    if (n >= 16 && sample.substr(0, 4) == "RIFF" && sample.substr(8, 4) == "WEBP") return "image/webp";
    if (n >= 10 && sample.substr(0, 3) == "\x1f\x8b\x08") return "application/gzip";
    if (n >= 22 && (sample.substr(0, 4) == "PK\003\004" || sample.substr(0, 4) == "PK\005\006"))
        return "application/zip";
    if (Utf16::has_bom(sample)) {
        if ((size & 1) || !Utf16::read_text(sample, probe_limit, [](unsigned) { return true; })) return {};
        return "text/plain";
    }
    auto utf8 = utf8_text(buf, n);
    if (utf8 == Utf8Probe::Text) {
        // Match Calc's complete first line, including a header-only sheet at EOF.
        auto line = sample.substr(0, sample.find('\n'));
        if (line.substr(0, 3) == "\xef\xbb\xbf") line.remove_prefix(3);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        return line == XdgRegistry::calc_header ? XdgRegistry::calc_mime : "text/plain";
    }
    if (!text_name) return "application/octet-stream";
    if (utf8 == Utf8Probe::Control || sample.substr(0, 3) == "\xef\xbb\xbf") return {};
    // Only classify the MIME family. SzpontEdit previews the full document
    // and asks for an interpretation before claiming any recovery data.
    sample = sample.substr(0, probe_limit);
    if (polish_text(sample, LegacyText::windows1250) || polish_text(sample, LegacyText::iso88592))
        return "text/plain";
    return {};
}

// Built-in fallback when the shared database is absent (e.g. rescue media).
static constexpr struct TextFormat {
    const char *mime;
    std::string_view extensions[5];
    std::string_view filename;
} text_formats[] = {
    // Content-only subtype: offer text editors without claiming every .txt file.
    {XdgRegistry::calc_mime, {}, {}},
    {"text/markdown", {".md", ".markdown", ".mdown", ".mkd"}, {}},
    {"text/csv", {".csv"}, {}},
    {"application/json", {".json"}, {}},
    {"application/xml", {".xml"}, {}},
    {"application/yaml", {".yaml", ".yml"}, {}},
    {"application/toml", {".toml"}, {}},
    {"text/x-csrc", {".c"}, {}},
    {"text/x-chdr", {".h"}, {}},
    {"text/x-c++src", {".cc", ".cpp", ".cxx"}, {}},
    {"text/x-c++hdr", {".hpp", ".hh", ".hxx"}, {}},
    {"text/x-python", {".py", ".pyw"}, {}},
    {"application/x-shellscript", {".sh", ".zsh", ".bash"}, {}},
    {"text/x-asm", {".asm", ".s"}, {}},
    {"text/x-makefile", {".mk"}, "Makefile"},
    {"text/x-patch", {".diff", ".patch"}, {}},
    {"text/tab-separated-values", {".tsv"}, {}},
};

struct StartupFile;
static int read_list(const std::string &, std::string &, StartupFile *, file_version_t *, const struct stat *);
static std::vector<std::string> data_dirs();

namespace {
struct MimeDatabase {
    struct Glob {
        std::string pattern, type;
        unsigned weight;
        bool sensitive, suffix;
    };
    std::vector<Glob> globs;
    std::map<std::string, std::string> aliases;
    std::map<std::string, std::vector<std::string>> parents;
    std::set<std::string> types;

    static bool valid(const std::string &type) {
        auto slash = type.find('/');
        return slash != type.npos && slash && slash + 1 < type.size() && type.size() <= 255 &&
            type.find('/', slash + 1) == type.npos &&
            type.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$&^_.+-/") == type.npos;
    }

    std::string canonical(std::string name) const {
        auto it = aliases.find(name);
        if (it == aliases.end()) return name;
        auto original = name;
        for (unsigned i = 0; i < 32; ++i) {
            name = it->second;
            it = aliases.find(name);
            if (it == aliases.end()) return name;
        }
        return original; // Cyclic or excessively long aliases.
    }

    MimeDatabase() {
        std::vector<std::pair<std::string, std::string>> edges;
        std::set<std::string> masked;
        for (const auto &dir : data_dirs()) {
            auto lines = [&](const char *file, auto parse) {
                std::string data;
                if (read_list(dir + "/mime/" + file, data, nullptr, nullptr, nullptr)) return;
                for (size_t pos = 0; pos < data.size();) {
                    auto end = data.find('\n', pos);
                    auto line = trim(data.substr(pos, end - pos));
                    if (!line.empty() && line.front() != '#' && line.size() <= 1024) parse(line);
                    if (end == data.npos) break;
                    pos = end + 1;
                }
            };
            auto relation = [&](const std::string &line, bool alias) {
                auto space = line.find_first_of(" \t");
                if (space == line.npos) return;
                auto key = line.substr(0, space), value = trim(line.substr(space + 1));
                if (!valid(key) || !valid(value) || key == value) return;
                if (alias) aliases.emplace(key, value);
                else edges.emplace_back(key, value);
            };
            lines("aliases", [&](const auto &s) { relation(s, true); });
            lines("subclasses", [&](const auto &s) { relation(s, false); });
            lines("types", [&](const auto &s) { if (valid(s)) types.insert(s); });
            std::set<std::string> deleted;
            lines("globs2", [&](const std::string &line) {
                auto colon = line.find(':');
                if (!colon || colon > 3 || line.find_first_not_of("0123456789") != colon) return;
                unsigned weight = atoi(line.c_str());
                auto end = line.find(':', colon + 1);
                if (weight > 100 || end == line.npos) return;
                auto type = line.substr(colon + 1, end - colon - 1);
                if (!valid(type) || masked.count(type)) return;
                auto flag = line.find(':', end + 1);
                auto pattern = line.substr(end + 1, flag - end - 1);
                if (pattern == "__NOGLOBS__") { deleted.insert(type); return; }
                if (pattern.empty() || pattern.size() > 255 || pattern.find('/') != pattern.npos) return;
                bool cs = flag != line.npos && ("," + line.substr(flag + 1) + ",").find(",cs,") != line.npos;
                bool suffix = pattern[0] == '*' && pattern.find_first_of("*?[\\", 1) == pattern.npos;
                globs.push_back({pattern, type, weight, cs, suffix});
                types.insert(type);
            });
            masked.insert(deleted.begin(), deleted.end());
        }
        // Existing profiles, transfer files and collection filters use the
        // historical shell type. Keep one writable key for both spellings.
        auto shell = aliases.find("application/x-shellscript");
        if (shell != aliases.end() && shell->second == "text/x-shellscript" && !aliases.count(shell->second)) {
            aliases.emplace(shell->second, shell->first);
            aliases.erase(shell);
        }
        for (auto &[key, value] : edges) parents[canonical(key)].push_back(canonical(value));
        // Stable sorting preserves data-home and XDG_DATA_DIRS order for ties.
        std::stable_sort(globs.begin(), globs.end(), [](const Glob &a, const Glob &b) {
            if (a.weight != b.weight) return a.weight > b.weight;
            return a.pattern.size() > b.pattern.size();
        });
    }

    std::string match(const std::string &name) const {
        for (const auto &g : globs) {
            if (g.suffix) {
                auto length = g.pattern.size() - 1;
                if (name.size() < length) continue;
                auto tail = name.c_str() + name.size() - length;
                auto suffix = g.pattern.c_str() + 1;
                if (g.sensitive ? strcmp(tail, suffix) : strcasecmp(tail, suffix)) continue;
            } else if (fnmatch(g.pattern.c_str(), name.c_str(), g.sensitive ? 0 : FNM_CASEFOLD)) continue;
            return canonical(g.type);
        }
        return {};
    }

    std::vector<std::string> lineage(const std::string &type) const {
        std::vector<std::string> result{canonical(type)};
        bool text = false;
        auto add = [&](const std::string &parent) {
            if (parent == "text/plain") text = true;
            else if (parent != "application/x-executable" && result.size() < 32 &&
                     std::find(result.begin(), result.end(), parent) == result.end()) result.push_back(parent);
        };
        for (size_t i = 0; i < result.size(); ++i) {
            if (result[i].compare(0, 5, "text/") == 0) text = true;
            for (const auto &format : text_formats) if (result[i] == format.mime) text = true;
            auto found = parents.find(result[i]);
            if (found != parents.end()) for (const auto &base : found->second) add(base);
        }
        if (text && result.front() != "text/plain") result.emplace_back("text/plain");
        return result;
    }
};

const MimeDatabase &mime_db() {
    // One immutable snapshot for all probes and association transactions in this session.
    static const MimeDatabase db;
    return db;
}
} // namespace

std::string_view XdgRegistry::document_parent(std::string_view mime) {
    auto family = mime_db().lineage(std::string(mime));
    return family.size() > 1 && family.back() == "text/plain" ? "text/plain" : "";
}

const std::vector<std::string> &XdgRegistry::document_types() {
    static const auto types = [] {
        std::vector<std::string> result{"text/plain", "image/png", "image/jpeg", "image/bmp", "inode/directory",
                                        settings_mime, calc_work_mime, files_mime, positions_mime, grep_report_mime};
        const auto &db = mime_db();
        std::set<std::string> seen(result.begin(), result.end());
        for (const auto &format : text_formats) {
            auto type = db.canonical(format.mime);
            if (seen.insert(type).second) result.push_back(type);
        }
        for (const auto &item : db.types) {
            auto type = db.canonical(item);
            if (seen.insert(type).second) result.push_back(type);
        }
        return result;
    }();
    return types;
}

std::string XdgRegistry::document_type(const std::string &name, const std::string &probe_path) {
    int error;
    return document_type(name, probe_path, error);
}

static std::string named_text_type(const std::string &name, const std::string &ext) {
    for (const auto &format : text_formats) {
        if (!format.filename.empty() && format.filename == name) return format.mime;
        for (auto suffix : format.extensions) if (!suffix.empty() && suffix == ext) return format.mime;
    }
    if (ext == ".txt" || ext == ".log" || ext == ".ini" || ext == ".conf" ||
        ext == ".cfg" || ext == ".rc" || ext == ".dirs" || ext == ".defaults" || ext == ".list" || ext == ".ld" ||
        ext == ".profile" || ext == ".shrc" || ext == ".bashrc" || ext == ".zshrc" ||
        is_known_text_name(name)) {
        return "text/plain";
    }
    return {};
}

std::string XdgRegistry::document_type(const std::string &name, const std::string &probe_path, int &error) {
    error = 0;
    auto dot = name.find_last_of('.');
    auto ext = dot == std::string::npos ? std::string{} : name.substr(dot);
    for (char &c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (ext == ".desktop") return {};
    auto kind = DocumentLaunch::manifest(name);
    const char *manifest = kind == DocumentLaunch::Manifest::Files ? files_mime :
                           kind == DocumentLaunch::Manifest::Positions ? positions_mime : nullptr;
    if (ext == ".szgrep" || ext == ".szgrep1") manifest = grep_report_mime;
    if (manifest) return probe_path.empty() ? manifest : probe_document(probe_path, false, error, manifest);
    const auto &db = mime_db();
    auto named = db.match(name.substr(name.rfind('/') + 1));
    if (named == grep_report_mime || named == calc_mime || named == calc_work_mime ||
        named == "application/x-desktop" || named == "application/x-executable" ||
        named == "application/x-sharedlib" || named.compare(0, 6, "inode/") == 0) named.clear();
    if (named.empty()) named = db.canonical(named_text_type(name, ext));
    if (probe_path.empty()) {
        if (ext == ".szsettings") return settings_mime;
        if (ext == ".szwork") return calc_work_mime;
        if (ext == ".png") return "image/png";
        if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
        if (ext == ".bmp") return "image/bmp";
        return named;
    }
    auto family = db.lineage(named);
    bool text = family.back() == "text/plain";
    auto detected = probe_document(probe_path, text, error, nullptr);
    if (detected.empty() || detected == "inode/directory" || detected == settings_mime || detected == calc_mime ||
        detected == calc_work_mime || detected == "image/png" || detected == "image/jpeg" || detected == "image/bmp") return detected;
    if (detected == "application/octet-stream" || detected == "text/plain") {
        if (named.empty() || named == "image/png" || named == "image/jpeg" || named == "image/bmp" ||
            named == "image/gif" || named == "image/webp" || named == "application/pdf" ||
            named == "application/gzip" || named == "application/zip" || named == settings_mime)
            return detected == "text/plain" ? detected : std::string{};
        return named;
    }
    if (!text && std::find(family.begin(), family.end(), detected) != family.end()) return named;
    return detected;
}

static bool enabled(const std::string &value) {
    return value == "true" || value == "1" || value == "yes";
}

// Split list values while decoding: \; is literal, but \\; ends an item.
static std::string decode_value(const std::string &value, std::vector<std::string> *items = nullptr) {
    std::string result;
    for (size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (items && c == ';') {
            if (!result.empty()) items->push_back(std::move(result));
            result.clear();
            continue;
        }
        if (c == '\\' && i + 1 < value.size()) {
            switch (value[i + 1]) {
                case ';': if (items) c = value[++i]; break;
                case '\\': ++i; break;
                case 's': c = ' '; ++i; break;
                case 'n': c = '\n'; ++i; break;
                case 't': c = '\t'; ++i; break;
                case 'r': c = '\r'; ++i; break;
                default: break;
            }
        }
        result += c;
    }
    if (items && !result.empty()) items->push_back(std::move(result));
    return result;
}

static std::vector<std::string> split_list(const std::string &value, char separator = ';') {
    std::vector<std::string> items;
    size_t start = 0;
    while (start < value.size()) {
        auto end = value.find(separator, start);
        auto item = trim(value.substr(start, end - start));
        if (!item.empty()) items.push_back(std::move(item));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return items;
}

static std::vector<std::string> locale_order() {
    const char *locale = getenv("LC_ALL");
    if (!locale || !*locale) locale = getenv("LC_MESSAGES");
    if (!locale || !*locale) locale = getenv("LANG");
    std::string session = locale ? locale : "";
    auto base = session.substr(0, session.find_first_of(".@"));
    if (base == "C" || base == "POSIX") return {};

    std::vector<std::string> result;
    const char *language = getenv("LANGUAGE");
    auto preferences = split_list(language ? language : "", ':');
    preferences.push_back(session);
    for (const auto &item : preferences) {
        auto region = item.substr(0, item.find_first_of(".@"));
        if (region == "C" || region == "POSIX") break;
        if (region.empty()) continue;
        auto at = item.find('@');
        auto modifier = at == std::string::npos ? std::string{} : item.substr(at);
        auto lang = region.substr(0, region.find('_'));
        // XDG: lang_COUNTRY@MOD, lang_COUNTRY, lang@MOD, lang.
        if (!modifier.empty()) result.push_back(region + modifier);
        result.push_back(region);
        if (lang == region) continue;
        if (!modifier.empty()) result.push_back(lang + modifier);
        result.push_back(lang);
    }
    return result;
}

static std::vector<std::string> current_desktops() {
    const char *current = getenv("XDG_CURRENT_DESKTOP");
    auto desktops = split_list(current ? current : "", ':');
    if (desktops.empty()) desktops.emplace_back("SzpontOS");
    return desktops;
}

static bool desktop_matches(const std::string &list) {
    auto names = split_list(list);
    for (const auto &desktop : current_desktops())
        if (std::find(names.begin(), names.end(), desktop) != names.end()) return true;
    return false;
}

static std::string local_uri(std::string path) {
    if (path.front() != '/') {
        char cwd[4096];
        if (!getcwd(cwd, sizeof(cwd))) return {};
        path = std::string(cwd) + (cwd[1] ? "/" : "") + path;
    }
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string uri = "file://";
    for (unsigned char c : path) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '/' || c == '-' || c == '.' || c == '_' || c == '~') uri += c;
        else {
            uri += '%';
            uri += hex[c >> 4];
            uri += hex[c & 15];
        }
    }
    return uri;
}

static std::vector<std::string> arguments(const XdgApp &app, const std::vector<std::string> &documents = {},
                                          bool require_file = false, const XdgAction *action = nullptr,
                                          bool *multiple = nullptr) {
    const auto &command = action ? action->exec : app.exec;
    const auto &icon = action && !action->icon.empty() ? action->icon : app.icon;
    std::vector<std::string> result;
    std::string token;
    bool quoted = false, started = false, file_field = false;
    for (const auto &document : documents)
        if (document.empty() || document.find('\0') != std::string::npos) return {};
    auto finish = [&]() {
        if (!started) return;
        // An omitted field must never promote a later argument to argv[0].
        if (result.empty()) {
            for (size_t i = 0; i < token.size(); ++i)
                if (token[i] == '%' && (++i == token.size() || token[i] != '%')) return;
        }
        if (token == "%F" || token == "%U") {
            // Expand local files only after tokenization, never as the executable.
            if (result.empty() || file_field) { result.clear(); return; }
            file_field = true;
            if (multiple) *multiple = true;
            for (const auto &document : documents) {
                result.push_back(token == "%U" ? local_uri(document) : document);
                if (result.back().empty()) return;
            }
        } else if (token == "%i") {
            if (!icon.empty()) {
                result.push_back("--icon");
                result.push_back(icon);
            }
        } else if (token != "%d" && token != "%D" && token != "%n" && token != "%N" &&
                   token != "%v" && token != "%m") {
            std::string expanded;
            bool valid = true;
            for (size_t i = 0; i < token.size(); ++i) {
                if (token[i] != '%') expanded += token[i];
                else if (i + 1 == token.size()) { valid = false; break; }
                else switch (token[++i]) {
                    case '%': expanded += '%'; break;
                    case 'c': expanded += app.name; break;
                    case 'k': expanded += app.desktop_file; break;
                    case 'f': case 'u': {
                        if (file_field || documents.size() > 1) return;
                        file_field = true;
                        if (!documents.empty()) {
                            auto value = token[i] == 'u' ? local_uri(documents.front()) : documents.front();
                            if (value.empty()) return;
                            expanded += value;
                        }
                        break;
                    }
                    default: valid = false; break;
                }
            }
            if (!valid) return;
            if (!documents.empty() || (token != "%f" && token != "%u")) result.push_back(std::move(expanded));
        }
        token.clear();
        started = false;
    };
    for (size_t i = 0; i < command.size(); ++i) {
        char c = command[i];
        if (c == '"') { quoted = !quoted; started = true; }
        else if (c == '\\') {
            if (++i == command.size()) return {};
            token += command[i];
            started = true;
        }
        else if (!quoted && isspace(static_cast<unsigned char>(c))) {
            finish();
            if (started) return {};
        } else { token += c; started = true; }
    }
    if (quoted) return {};
    finish();
    if (started || result.empty() || result.front().empty() || ((!documents.empty() || require_file) && !file_field)) return {};
    return result;
}

static bool executable_file(const std::string &path) {
    struct stat st{};
    return access(path.c_str(), X_OK) == 0 && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

static bool executable(const std::string &name, const std::string &directory = {}) {
    if (name.empty()) return false;
    // Match execvp after the child's chdir, without changing the desktop's cwd.
    auto available = [&](const std::string &candidate) {
        if (directory.empty() || candidate.front() == '/') return executable_file(candidate);
        return executable_file(directory + "/" + candidate);
    };
    if (name.find('/') != std::string::npos) return available(name);
    const char *path = getenv("PATH");
    std::string directories = path ? path : "/bin:/usr/bin";
    size_t start = 0;
    while (start <= directories.size()) {
        auto end = directories.find(':', start);
        auto dir = directories.substr(start, end - start);
        if (!dir.empty() && available(dir + "/" + name)) return true;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return false;
}

enum class EntryMode { Menu, Mime, Autostart };

static bool valid_command(const std::vector<std::string> &args, const std::string &directory) {
    if (args.empty() || !executable(args.front(), directory)) return false;
    const auto &bin = args.front();
    if (bin.substr(bin.find_last_of('/') + 1) == "szponterm" && args.size() > 1 && args[1] == "-e")
        return args.size() >= 3 && executable(args[2], directory);
    return true;
}

struct StartupFile {
    StartupSchedule schedule;
    bool scheduled{}, invalid_schedule{};
    std::string path, data, reason;
    file_version_t version{};
    bool writable{};
    size_t section{}, hidden{std::string::npos}, hidden_length{};
};

static int read_list(const std::string &path, std::string &data, StartupFile *startup = nullptr,
                     file_version_t *snapshot = nullptr, const struct stat *entry = nullptr);

static XdgApp parse_entry(const std::string &filepath, EntryMode mode, const std::string &data,
                          StartupFile *startup = nullptr) {
    XdgApp app;
    app.desktop_file = filepath;

    bool in_entry = false, application = mode != EntryMode::Autostart;
    bool desktop_visible = true;
    const auto locales = locale_order();
    struct ActionSection {
        XdgAction action;
        size_t rank = std::string::npos;
        std::set<std::string> keys;
        bool invalid = false;
    };
    std::map<std::string, ActionSection> sections;
    ActionSection *section = nullptr;
    std::vector<std::string> order;
    bool listed = false;
    std::string raw_keywords;
    struct Translation {
        const char *key;
        std::string &text;
        size_t rank = std::string::npos;
    } translations[] = {{"Name", app.name}, {"GenericName", app.generic_name}, {"Comment", app.comment},
                        {"Keywords", raw_keywords}};
    size_t offset = 0;
    while (offset < data.size()) {
        auto start = offset;
        auto end = data.find('\n', start);
        if (end == std::string::npos) end = data.size();
        offset = end + (end < data.size());
        if (end - start >= 2047) {
            if (startup) { startup->reason = "Line too long"; return app; }
            if (section) section->invalid = true;
            else if (in_entry) return {};
            continue;
        }
        auto text = trim(data.substr(start, end - start));
        if (text.empty() || text.front() == '#' || text.front() == ';') continue;
        if (text.front() == '[') {
            in_entry = text == "[Desktop Entry]";
            if (startup && in_entry) startup->section = offset;
            section = nullptr;
            constexpr char prefix[] = "[Desktop Action ";
            if (mode == EntryMode::Menu && text.compare(0, sizeof(prefix) - 1, prefix) == 0 && text.back() == ']') {
                auto id = text.substr(sizeof(prefix) - 1, text.size() - sizeof(prefix));
                constexpr char allowed[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.";
                if (id.empty() || id.find_first_not_of(allowed) != std::string::npos) continue;
                auto [it, inserted] = sections.try_emplace(id);
                section = &it->second;
                section->action.id = id;
                if (!inserted) section->invalid = true;
            }
            continue;
        }
        if (!in_entry && !section) continue;
        auto eq = text.find('=');
        if (eq == std::string::npos) {
            if (section) section->invalid = true;
            continue;
        }
        auto key = trim(text.substr(0, eq));
        auto value = trim(text.substr(eq + 1));
        if (startup && key == "X-Szpont-Startup") {
            if (startup->scheduled || !startup->schedule.parse(value)) startup->invalid_schedule = true;
            startup->scheduled = true;
            continue;
        }
        const bool keywords = key == "Keywords" || key.compare(0, 9, "Keywords[") == 0;
        if (!keywords) value = decode_value(value);
        if (section) {
            if (!section->keys.insert(key).second) section->invalid = true;
            if (key == "Exec") section->action.exec = value;
            else if (key == "Icon") section->action.icon = value;
            if (key != "Name" && key.compare(0, 5, "Name[") != 0) continue;
        }
        if (mode == EntryMode::Menu && key == "Actions") {
            if (listed) order.clear();
            else order = split_list(value);
            listed = true;
        } else if (key == "Exec") app.exec = value;
        else if (key == "Icon") app.icon = value;
        else if (key == "Categories") app.categories = value;
        else if (key == "MimeType") app.mime_types = split_list(value);
        else if (key == "StartupWMClass") app.startup_class = value;
        else if (key == "TryExec") app.try_exec = value;
        else if (key == "Path") app.path = value;
        else if (key == "Type") application = value == "Application";
        else if (key == "Terminal") app.terminal = enabled(value);
        else if (key == "NoDisplay") app.no_display = enabled(value);
        else if (key == "Hidden") {
            app.hidden = enabled(value);
            if (startup) {
                startup->hidden = startup->data.find('=', start) + 1;
                auto end = startup->data.find_first_of("\r\n", startup->hidden);
                startup->hidden_length = std::min(end, offset) - startup->hidden;
            }
        }
        else if (key == "OnlyShowIn" && !desktop_matches(value)) desktop_visible = false;
        else if (key == "NotShowIn" && desktop_matches(value)) desktop_visible = false;
        else if (!value.empty() || keywords) {
            auto bracket = key.find('[');
            size_t rank = locales.size(); // unlocalized fallback
            if (bracket != std::string::npos) {
                if (key.back() != ']') continue;
                auto tag = key.substr(bracket + 1, key.size() - bracket - 2);
                auto match = std::find(locales.begin(), locales.end(), tag);
                if (match == locales.end()) continue;
                rank = match - locales.begin();
                key.resize(bracket);
            }
            if (section) {
                if (key == "Name" && rank <= section->rank) {
                    section->rank = rank;
                    section->action.name = value;
                }
                continue;
            }
            for (auto &field : translations) {
                if (key != field.key || rank > field.rank) continue;
                field.rank = rank;
                field.text = value;
            }
        }
    }
    decode_value(raw_keywords, &app.keywords);
    if (startup) {
        if (!application) startup->reason = "Not an Application";
        else if (!desktop_visible) startup->reason = "Excluded by OnlyShowIn / NotShowIn";
        else if (startup->invalid_schedule) startup->reason = "Invalid startup schedule";
        else if (app.name.empty()) startup->reason = "Missing Name";
        else if (!app.try_exec.empty() && !executable(app.try_exec)) startup->reason = "TryExec unavailable";
        else if (!valid_command(arguments(app), app.path)) startup->reason = "Invalid or unavailable Exec";
        return app;
    }
    // Menu restrictions do not invalidate an otherwise usable MIME handler.
    app.no_display = app.no_display || !desktop_visible;
    if (!application || app.hidden) { app.no_display = true; app.exec.clear(); }
    if (!app.no_display && !app.exec.empty()) {
        for (const auto &id : order) {
            auto it = sections.find(id);
            if (it == sections.end() || it->second.invalid) continue;
            auto &action = it->second.action;
            if (trim(action.name).empty()) continue;
            auto args = arguments(app, {}, false, &action);
            if (!valid_command(args, app.path)) continue;
            app.actions.push_back(std::move(action));
            sections.erase(it); // repeated IDs in Actions= appear only once
        }
    }
    return app;
}

static std::vector<std::string> system_dirs(const char *key, const char *fallback) {
    const char *value = getenv(key);
    std::vector<std::string> dirs;
    for (const auto &dir : split_list(value && *value ? value : fallback, ':')) {
        if (dir.front() == '/' && std::find(dirs.begin(), dirs.end(), dir) == dirs.end()) dirs.push_back(dir);
    }
    return dirs;
}

static std::vector<std::string> data_dirs() {
    std::vector<std::string> directories;
    const char *data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (data && *data == '/') directories.emplace_back(data);
    else if (home && *home == '/') directories.emplace_back(std::string(home) + "/.local/share");
    for (const auto &dir : system_dirs("XDG_DATA_DIRS", "/usr/local/share:/usr/share"))
        directories.push_back(dir);
    return directories;
}

static std::vector<std::string> application_dirs() {
    auto directories = data_dirs();
    for (auto &dir : directories) dir += "/applications";
    return directories;
}

static std::string desktop_id(const std::string &path, size_t start) {
    auto id = path.substr(start);
    if (id.size() >= 8 && id.compare(id.size() - 8, 8, ".desktop") == 0) id.resize(id.size() - 8);
    std::replace(id.begin(), id.end(), '/', '-');
    return id;
}

XdgApp XdgRegistry::load_entry(const std::string &filepath) {
    struct stat st{};
    std::string data;
    if (stat(filepath.c_str(), &st) || !S_ISREG(st.st_mode) ||
        read_list(filepath, data, nullptr, nullptr, &st) || data.empty()) return {};
    auto app = parse_entry(filepath, EntryMode::Menu, data);
    if (app.desktop_file.empty()) return app;
    auto start = filepath.find_last_of('/') + 1;
    for (const auto &root : application_dirs()) {
        if (filepath.compare(0, root.size() + 1, root + "/") == 0) {
            app.application_dir = root;
            start = root.size() + 1;
            break;
        }
    }
    app.id = desktop_id(filepath, start);
    return app;
}

using DefaultIssue = XdgRegistry::DefaultIssue;

static std::vector<XdgApp> installed_apps(const std::vector<std::string> &directories, EntryMode mode,
                                          int &error, const XdgRegistry::DirectoryObserver &observe = {},
                                          XdgRegistry::DefaultAudit *audit = nullptr) {
    error = 0;
    auto fail = [&](int reason) {
        error = observed_error(reason);
        return std::vector<XdgApp>{};
    };
    const bool menu = mode == EntryMode::Menu;
    std::vector<XdgApp> apps;
    std::set<std::string> seen;
    for (const auto &root : directories) {
        // Finish each layer before the next. Visit flat files first and break
        // ID collisions between subdirectories in deterministic path order.
        std::map<std::string, file_version_t> pending{{root, {}}};
        while (!pending.empty()) {
            auto [directory, expected] = *pending.begin();
            pending.erase(pending.begin());
            if (observe && !observe(directory)) return fail(ECANCELED);
            std::unique_ptr<DIR, int (*)(DIR *)> dir(opendir(directory.c_str()), closedir);
            if (!dir) {
                if (directory == root && errno == ENOENT) continue;
                return fail(errno);
            }
            int fd = dirfd(dir.get());
            file_version_t before{};
            struct stat opened{};
            if (fversion(fd, &before) || fstat(fd, &opened)) return fail(errno);
            if (!S_ISDIR(opened.st_mode)) return fail(directory == root ? EINVAL : EAGAIN);
            if (directory != root && memcmp(&before, &expected, sizeof(before))) return fail(EAGAIN);
            for (;;) {
                errno = 0;
                auto *entry = readdir(dir.get());
                if (!entry) {
                    if (errno == EINTR) continue;
                    if (errno) return fail(errno);
                    break;
                }
                std::string name(entry->d_name);
                if (name == "." || name == "..") continue;
                bool desktop = name.size() > 8 && name.compare(name.size() - 8, 8, ".desktop") == 0;
                auto path = directory + "/" + name;
                struct stat st{};
                if (lstat(path.c_str(), &st)) return fail(errno);
                if (S_ISDIR(st.st_mode)) {
                    // The parent may already be closed when this child is visited.
                    file_version_t child{};
                    if (szpont_lversion(path.c_str(), &child)) return fail(errno);
                    pending.emplace(std::move(path), child);
                    continue;
                }
                if (!desktop) continue;
                // Claim the ID before validation: Hidden and invalid overrides mask lower layers.
                auto id = desktop_id(path, root.size() + 1);
                if (!seen.insert(id).second) continue;
                const bool tracked = audit && audit->stored == id + ".desktop";
                if (tracked) audit->issue = DefaultIssue::InvalidDesktop;
                // Allow symlinked files, never descend through a symlink or open a FIFO.
                if (S_ISLNK(st.st_mode) && stat(path.c_str(), &st)) {
                    if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP) continue;
                    return fail(errno);
                }
                if (!S_ISREG(st.st_mode)) continue;
                std::string data;
                if (int err = read_list(path, data, nullptr, nullptr, &st)) return fail(err);
                if (data.empty()) continue;
                auto app = parse_entry(path, mode, data);
                if (app.hidden) {
                    if (tracked) audit->issue = DefaultIssue::Hidden;
                    continue;
                }
                if (app.name.empty()) continue;
                if (!app.try_exec.empty() && !executable(app.try_exec)) {
                    if (tracked) audit->issue = DefaultIssue::ProgramUnavailable;
                    continue;
                }
                if (menu && app.no_display) continue;
                auto args = arguments(app, {}, mode == EntryMode::Mime);
                if (!valid_command(args, app.path)) {
                    if (tracked && !args.empty()) audit->issue = DefaultIssue::ProgramUnavailable;
                    continue;
                }
                if (tracked && app.document_batch_size()) audit->issue = DefaultIssue::UnsupportedMime;
                app.id = std::move(id);
                app.application_dir = root;
                apps.push_back(std::move(app));
            }
            if (int err = verify_read(fd, directory, opened, before)) return fail(err);
            if (closedir(dir.release())) return fail(errno);
        }
    }
    XdgNameOrder order;
    std::sort(apps.begin(), apps.end(), std::cref(order));
    return apps;
}

static std::string config_directory() {
    const char *config = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (config && *config == '/') return config;
    if (home && *home == '/') return std::string(home) + "/.config";
    return {};
}

static int read_list(const std::string &path, std::string &data, StartupFile *startup,
                     file_version_t *snapshot, const struct stat *entry) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY | (startup || entry ? 0 : O_NOFOLLOW));
    if (fd < 0) return errno;
    struct stat st{};
    file_version_t local{};
    if (startup) snapshot = &startup->version;
    else if (!snapshot) snapshot = &local;
    int error = snapshot && fversion(fd, snapshot) ? errno : 0;
    if (!error && fstat(fd, &st)) error = errno;
    if (!error && entry && (entry->st_dev != st.st_dev || entry->st_ino != st.st_ino ||
                            entry->st_size != st.st_size || !S_ISREG(st.st_mode))) error = EAGAIN;
    if (!error && !S_ISREG(st.st_mode)) error = EINVAL;
    if (startup && !error) {
        startup->writable = st.st_uid == geteuid() && st.st_nlink == 1;
    }
    constexpr size_t max_size = 4 * 1024 * 1024;
    bool oversized = !error && st.st_size > static_cast<off_t>(max_size);
    char buf[4096];
    while (!error && !oversized) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) error = errno;
        if (n <= 0) break;
        if (data.size() + n > max_size) error = EIO;
        else data.append(buf, n);
    }
    if (!error && snapshot) error = verify_read(fd, path, st, *snapshot);
    if (!error && !oversized && data.size() != static_cast<size_t>(st.st_size)) error = EIO;
    if (close(fd) && !error) error = errno;
    if (error) return observed_error(error);
    if (oversized || data.find('\0') != std::string::npos) {
        if (!entry) return oversized ? EFBIG : EINVAL;
        data.clear(); // Invalid desktop entry: still masks the same ID in lower layers.
    }
    return 0;
}

struct ScheduleSnapshot : AutostartProfile {
    file_version_t version{};
};

struct XdgRegistry::AutostartVersion {
    std::shared_ptr<const ScheduleSnapshot> profile;
    StartupSchedule inherited;
    std::string directory, filename, inherited_keys;
    StartupFile local, system;
    file_version_t parent{}; // pin the directory for undo, including a removed mask
};

static constexpr char startup_mask[] = "[Desktop Entry]\nHidden=true\nX-SzpontSettings-Mask=true\n";

static std::string startup_directory() {
    auto config = config_directory();
    return config.empty() ? config : config + "/autostart";
}

static std::vector<std::string> system_startup_dirs() {
    auto dirs = system_dirs("XDG_CONFIG_DIRS", "/etc/xdg");
    for (auto &dir : dirs) dir += "/autostart";
    return dirs;
}

static int startup_file(const std::string &path, StartupFile &file) {
    struct stat st{};
    int error = lstat(path.c_str(), &st) ? errno : 0;
    if (error == ENOENT) return error;
    file.path = path;
    bool link = !error && S_ISLNK(st.st_mode);
    if (link && stat(path.c_str(), &st)) {
        error = errno;
        st = {};
        if (error == ENOENT || error == ENOTDIR || error == ELOOP) error = 0;
    }
    if (!error && S_ISREG(st.st_mode)) error = read_list(path, file.data, &file, nullptr, &st);
    if (error || file.data.empty()) {
        file.data.clear();
        file.reason = "Unreadable or invalid file";
        file.writable = false;
    } else if (link) file.writable = false;
    return error;
}

static XdgApp startup_app(StartupFile &file, const std::string &id) {
    XdgApp app;
    if (file.reason.empty()) app = parse_entry(file.path, EntryMode::Autostart, file.data, &file);
    app.desktop_file = file.path;
    app.id = id;
    return app;
}

// Some tools write just Hidden=true. Complete such a mask in place, taking
// only missing main-section keys and retaining all local text and actions.
static std::string missing_startup_keys(const StartupFile &local, const StartupFile &system) {
    std::set<std::string> keys;
    std::string missing;
    for (auto file : {&local, &system}) {
        for (size_t pos = file->section; pos < file->data.size();) {
            auto end = file->data.find('\n', pos);
            auto line = trim(file->data.substr(pos, end - pos));
            if (!line.empty() && line.front() == '[') break;
            auto eq = line.find('=');
            if (eq != std::string::npos && line.front() != '#' && line.front() != ';') {
                auto key = trim(line.substr(0, eq));
                if (file == &local) keys.insert(key);
                else if (!keys.count(key)) missing += line + '\n';
            }
            if (end == std::string::npos) break;
            pos = end + 1;
        }
    }
    return missing;
}

static std::string startup_hidden(const StartupFile &file, bool hidden, const std::string &inherited = {}) {
    auto data = file.data;
    if (file.hidden != std::string::npos) data.replace(file.hidden, file.hidden_length, hidden ? "true" : "false");
    else if (file.section >= 2 && hidden)
        data.insert(file.section, data[file.section - 2] == '\r' ? "Hidden=true\r\n" : "Hidden=true\n");
    if (!inherited.empty()) data.insert(file.section, inherited);
    return data;
}

std::vector<XdgRegistry::AutostartEntry> XdgRegistry::autostart_entries() {
    int error;
    return autostart_entries(error);
}

std::vector<XdgRegistry::AutostartEntry> XdgRegistry::autostart_entries(int &error, const DirectoryObserver &observe) {
    error = 0;
    auto local = startup_directory();
    auto dirs = system_startup_dirs();
    std::map<std::string, AutostartVersion> files;
    struct Root {
        std::string path;
        file_version_t version{};
        bool missing{};
    };
    std::vector<Root> roots;
    auto scan = [&](const std::string &directory, bool user) -> int {
        if (observe && !observe(directory)) return ECANCELED;
        roots.push_back({directory});
        auto &root = roots.back();
        std::unique_ptr<DIR, int (*)(DIR *)> dir(opendir(directory.c_str()), closedir);
        if (!dir) {
            if (errno != ENOENT) return errno;
            root.missing = true;
            return 0;
        }
        int fd = dirfd(dir.get());
        struct stat opened{};
        if (fstat(fd, &opened) || fversion(fd, &root.version)) return errno;
        if (!S_ISDIR(opened.st_mode)) return ENOTDIR;
        for (;;) {
            errno = 0;
            auto *de = readdir(dir.get());
            if (!de) {
                if (errno == EINTR) continue;
                if (errno) return errno;
                break;
            }
            std::string name(de->d_name);
            if (name.size() <= 8 || name.compare(name.size() - 8, 8, ".desktop")) continue;
            auto &item = files[name];
            auto &file = user ? item.local : item.system;
            if (!file.path.empty()) continue;
            int issue = startup_file(directory + "/" + name, file);
            if (issue == ENOENT || issue == EAGAIN) return EAGAIN;
            if (issue && !error && (user || item.local.path.empty())) error = issue;
        }
        if (int issue = verify_read(fd, directory, opened, root.version)) return issue;
        return closedir(dir.release()) ? errno : 0;
    };
    int failure = local.empty() ? 0 : scan(local, true);
    for (const auto &dir : dirs) {
        if (failure) break;
        failure = scan(dir, false);
    }
    if (failure) { error = failure; return {}; }

    auto profile = std::make_shared<ScheduleSnapshot>();
    if (!local.empty() && !roots.front().missing) {
        auto path = local + "/" + AutostartProfile::filename;
        std::string data;
        int issue = read_list(path, data, nullptr, &profile->version);
        if (issue != ENOENT && (issue || !profile->parse(data))) {
            error = issue ? issue : EINVAL;
            return {};
        }
    }

    std::vector<AutostartEntry> entries;
    for (auto &[name, version] : files) {
        auto &own = version.local, &system = version.system;
        if (own.path.empty() && system.path.empty()) continue;
        version.directory = local;
        if (!local.empty()) version.parent = roots.front().version;
        version.filename = name;
        auto id = desktop_id(name, 0);
        AutostartEntry entry;
        entry.user = !own.path.empty();
        if (!system.path.empty()) {
            auto app = startup_app(system, id);
            entry.default_enabled = !app.hidden && system.reason.empty();
            (entry.user ? entry.system : entry.app) = std::move(app);
        }
        if (entry.user) entry.app = startup_app(own, id);
        const auto &effective = entry.user ? own : system;
        entry.skip_reason = entry.app.hidden ? "Disabled (Hidden)" : effective.reason;
        bool managed = entry.user && own.data == startup_mask;
        entry.default_schedule = system.schedule;
        entry.schedule = managed ? system.schedule : effective.schedule;
        entry.editable = !local.empty() && (!entry.user || own.writable) &&
                         (managed ? entry.default_enabled : effective.reason.empty());
        if (!managed && entry.user && entry.app.hidden && entry.app.exec.empty() && own.writable &&
            entry.default_enabled && own.section && own.hidden >= own.section) {
            version.inherited_keys = missing_startup_keys(own, system);
            StartupFile preview;
            preview.path = own.path;
            preview.data = startup_hidden(own, false, version.inherited_keys);
            auto enabled = startup_app(preview, id);
            entry.schedule = preview.schedule;
            entry.editable = preview.reason.empty() && !enabled.hidden;
        }
        if (system.path.empty()) entry.default_enabled = true;
        version.profile = profile;
        version.inherited = entry.schedule;
        auto scheduled = profile->rows.find(id);
        if (scheduled != profile->rows.end()) entry.schedule = scheduled->second;
        entry.version = std::make_shared<AutostartVersion>(std::move(version));
        entries.push_back(std::move(entry));
    }
    XdgNameOrder order;
    std::sort(entries.begin(), entries.end(), [&order](const auto &a, const auto &b) {
        return order(a.app, b.app);
    });
    // A higher-priority directory (even a previously absent one) may have
    // gained a mask while we were reading the lower layers. Check it last.
    for (auto it = roots.rbegin(); it != roots.rend(); ++it) {
        int fd = open(it->path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) {
            if (it->missing && errno == ENOENT) continue;
            error = observed_error(errno);
            return {};
        }
        file_version_t current{};
        int issue = fversion(fd, &current) ? errno : 0;
        if (close(fd) && !issue) issue = errno;
        if (issue || it->missing || memcmp(&current, &it->version, sizeof(current))) {
            error = issue ? issue : EAGAIN;
            return {};
        }
    }
    return entries;
}

std::vector<XdgApp> XdgRegistry::scan_autostart() {
    int error;
    return scan_autostart(error);
}

std::vector<XdgApp> XdgRegistry::scan_autostart(int &error, const DirectoryObserver &observe) {
    std::vector<XdgApp> apps;
    for (auto &entry : autostart_entries(error, observe))
        if (entry.active()) apps.push_back(std::move(entry.app));
    return apps;
}

// Keep byte offsets so comments, unknown sections and line endings survive edits.
struct Association {
    size_t section{std::string::npos};
    std::vector<std::pair<size_t, size_t>> lines;
    std::vector<std::string> ids;

    std::string extract(const std::string &data) const {
        std::string result;
        for (auto [pos, length] : lines) result.append(data, pos, length);
        // Appending an unrelated key may terminate the previous last line.
        if (!result.empty() && result.back() != '\n') result += '\n';
        return result;
    }
};

struct MimeLayer {
    Association defaults, added, removed;
};

static MimeLayer lookup(const std::string &data, const std::string &mime, bool desktop = false) {
    MimeLayer layer;
    Association *match = nullptr;
    for (size_t pos = 0, next; pos < data.size(); pos = next) {
        next = data.find('\n', pos);
        next = next == std::string::npos ? data.size() : next + 1;
        auto line = trim(data.substr(pos, next - pos));
        if (line.empty()) continue;
        if (line.front() == '[') {
            if (line == "[Default Applications]") match = &layer.defaults;
            else if (!desktop && line == "[Added Associations]") match = &layer.added;
            else if (!desktop && line == "[Removed Associations]") match = &layer.removed;
            else match = nullptr;
            if (match && match->section == std::string::npos) match->section = next;
        } else if (match) {
            auto eq = line.find('=');
            if (eq == std::string::npos || mime_db().canonical(trim(line.substr(0, eq))) != mime_db().canonical(mime)) continue;
            for (auto &id : split_list(line.substr(eq + 1))) match->ids.push_back(std::move(id));
            match->lines.emplace_back(pos, next - pos);
        }
    }
    return layer;
}

static std::vector<std::string> mime_profiles() {
    std::vector<std::string> profiles;
    for (auto name : current_desktops()) {
        if (name == "." || name == ".." || name.size() > 241 ||
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
            continue;
        for (char &c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        name += "-mimeapps.list";
        if (std::find(profiles.begin(), profiles.end(), name) == profiles.end()) profiles.push_back(std::move(name));
    }
    if (profiles.empty()) profiles.emplace_back("szpontos-mimeapps.list");
    return profiles;
}

static int recover_associations(const std::string &directory, file_version_t &parent, bool read_only = false);

std::vector<XdgApp> XdgRegistry::resolve(const std::string &mime, Version *version, int *error,
                                         const std::string *user_data, DefaultAudit *audit, bool read_only) {
    if (error) *error = 0;
    if (version) *version = {};
    if (mime.empty()) return {};
    auto config = config_directory();
    // Staged reads and audits supply an already captured profile.
    file_version_t config_parent{};
    if (!user_data && !config.empty()) {
        if (int reason = recover_associations(config, config_parent, read_only)) {
            if (error) *error = reason;
            errno = reason;
            return {};
        }
    }
    auto dirs = application_dirs();
    int failure = 0;
    auto apps = installed_apps(dirs, EntryMode::Mime, failure, {},
                               audit && audit->issue == DefaultIssue::MissingDesktop ? audit : nullptr);
    if (failure || config.empty()) {
        if (error) *error = failure ? failure : EINVAL;
        return {};
    }
    struct Matches {
        std::string type;
        std::vector<std::string> defaults, added;
        std::set<std::string> decided, eligible, removed;
    };
    auto family = mime_db().lineage(mime);
    std::vector<Matches> matches(family.size());
    for (size_t i = 0; i < family.size(); ++i) matches[i].type = family[i];
    auto &exact = matches.front();
    size_t local_defaults = 0;
    std::set<std::string> visited;
    const auto profiles = mime_profiles();
    if (version) {
        version->directory = config;
        version->parent = config_parent;
        version->filename = profiles.front();
        version->mime = mime;
    }
    auto apply_file = [&](const std::string &directory, const std::string &name, bool desktop) {
        if (failure) return;
        const bool primary = directory == config && name == profiles.front();
        auto path = directory + "/" + name;
        std::string contents;
        const bool staged = primary && user_data;
        if (!staged) {
            int err = read_list(path, contents, nullptr, primary && version ? &version->profile : nullptr);
            if (err && err != ENOENT) {
                failure = err;
                return;
            }
        }
        const auto &data = staged ? *user_data : contents;
        // Resolve the entire inheritance graph from one read, including staged changes.
        for (auto &item : matches) {
            auto *match = &item;
            auto layer = lookup(data, match->type, desktop);
            if (version) {
                if (primary) {
                    auto &lines = match == &exact ? version->lines : version->parent_lines;
                    lines += layer.defaults.extract(data);
                    if (match == &exact) local_defaults = layer.defaults.ids.size();
                } else version->inherited.push_back({path, layer.defaults.extract(data),
                                                      layer.added.extract(data), layer.removed.extract(data)});
            }
            match->defaults.insert(match->defaults.end(), layer.defaults.ids.begin(), layer.defaults.ids.end());
            for (const auto &id : layer.removed.ids)
                if (match->decided.insert(id).second) match->removed.insert(id);
            for (const auto &id : layer.added.ids) {
                if (!match->decided.insert(id).second) continue;
                match->eligible.insert(id);
                match->added.push_back(id);
            }
        }
    };
    auto apply = [&](const std::string &directory) {
        if (!visited.insert(directory).second) return;
        for (const auto &name : profiles) apply_file(directory, name, true);
        apply_file(directory, "mimeapps.list", false);
    };
    apply(config);
    for (const auto &dir : system_dirs("XDG_CONFIG_DIRS", "/etc/xdg")) apply(dir);
    for (const auto &dir : dirs) {
        apply(dir);
        // Lower data directories cannot change a higher-priority desktop entry.
        for (const auto &app : apps) {
            auto id = app.id + ".desktop";
            if (app.application_dir != dir) continue;
            const auto &types = app.mime_types;
            for (auto &match : matches) {
                if (!match.decided.insert(id).second) continue;
                if (std::any_of(types.begin(), types.end(), [&](const auto &type) {
                    return mime_db().canonical(type) == match.type;
                })) match.eligible.insert(id);
            }
        }
    }
    if (failure) {
        if (error) *error = failure;
        if (version) *version = {};
        return {};
    }
    std::map<std::string, XdgApp *> available;
    for (auto &app : apps) available.emplace(app.id + ".desktop", &app);
    std::vector<XdgApp> ordered;
    auto append = [&](const std::string &id) {
        if (exact.removed.count(id)) return; // Never reintroduce a removed subtype via its parent.
        auto entry = available.find(id);
        if (entry == available.end() || !entry->second->document_batch_size()) return;
        if (version) version->handlers.push_back(entry->second->desktop_file);
        ordered.push_back(std::move(*entry->second));
        available.erase(entry);
    };
    // A subtype override may explicitly select a plain-text-only editor.
    // The writable profile is read first. Only a usable exact override is
    // local; a stale ID or a preference for the parent MIME type is not.
    for (size_t i = 0; i < exact.defaults.size(); ++i) {
        const auto &id = exact.defaults[i];
        if (std::none_of(matches.begin(), matches.end(), [&](const auto &m) { return m.eligible.count(id); })) continue;
        append(id);
        if (version && i < local_defaults && !ordered.empty()) version->local_default = true;
    }
    // Prefer the bundled manager over alphabetical discovery, subject to
    // the same eligibility, override and removal rules as other handlers.
    if (mime == "inode/directory" && exact.eligible.count("szponter.desktop")) append("szponter.desktop");
    for (const auto &id : exact.added) append(id);
    // Inherit configured preferences before falling back to desktop discovery.
    for (size_t i = 1; i < matches.size(); ++i) {
        const auto &parent = matches[i];
        for (const auto &id : parent.defaults) {
            if (!parent.removed.count(id) && std::any_of(matches.begin() + i, matches.end(),
                [&](const auto &m) { return m.eligible.count(id); })) append(id);
        }
        for (const auto &id : parent.added) append(id);
    }
    for (const auto &match : matches) {
        const auto ranked = ordered.size();
        for (const auto &app : apps) {
            auto id = app.id + ".desktop";
            if (match.eligible.count(id)) append(id);
        }
        // A translated display name is not a change to the MIME configuration.
        if (version) std::sort(version->handlers.begin() + ranked, version->handlers.end());
    }
    if (audit) {
        if (!ordered.empty()) audit->effective = ordered.front().id + ".desktop";
        if (audit->issue == DefaultIssue::UnsupportedMime && exact.removed.count(audit->stored))
            audit->issue = DefaultIssue::Removed;
    }
    return ordered;
}

std::vector<XdgApp> XdgRegistry::scan_menu(const DirectoryObserver &observe) {
    int error;
    return scan_menu(observe, error);
}

std::vector<XdgApp> XdgRegistry::scan_menu(const DirectoryObserver &observe, int &error) {
    return installed_apps(application_dirs(), EntryMode::Menu, error, observe);
}

std::vector<XdgApp> XdgRegistry::scan_applications(const std::string &mime) {
    if (mime.empty()) return scan_menu({});
    return resolve(mime, nullptr, nullptr);
}

int XdgRegistry::read_version(const std::string &mime, Version &version) {
    int error = 0;
    resolve(mime, &version, &error);
    if (error || mime.empty()) {
        version = {};
        return error ? error : EINVAL;
    }
    return 0;
}

std::vector<XdgApp> XdgRegistry::scan_applications(const std::string &mime, Version &version, int &error) {
    return resolve(mime, &version, &error);
}

XdgApp XdgRegistry::read_only_default(const std::string &mime, Version &version, int &error) {
    auto apps = resolve(mime, &version, &error, nullptr, nullptr, true);
    return apps.empty() ? XdgApp{} : std::move(apps.front());
}

XdgApp XdgRegistry::default_application(const std::string &mime_type, int *read_error) {
    auto apps = resolve(mime_type, nullptr, read_error);
    return apps.empty() ? XdgApp{} : std::move(apps.front());
}

XdgApp XdgRegistry::default_application(const std::string &mime_type, const std::vector<XdgApp> &apps,
                                        int *read_error, Version *version) {
    for (const auto &handler : resolve(mime_type, version, read_error)) {
        for (const auto &app : apps) if (app.id == handler.id) return handler;
    }
    return {};
}

static void replace_association(std::string &data, const std::string &mime, const std::string &lines) {
    auto match = lookup(data, mime).defaults;
    for (auto i = match.lines.rbegin(); i != match.lines.rend(); ++i)
        data.erase(i->first, i->second);
    if (!lines.empty()) {
        size_t pos = match.lines.empty() ? match.section : match.lines.front().first;
        if (pos == std::string::npos) {
            if (!data.empty() && data.back() != '\n') data += '\n';
            data += "[Default Applications]\n";
            pos = data.size();
        }
        if (pos && data[pos - 1] != '\n') data.insert(pos++, "\n");
        data.insert(pos, lines);
    }
}

using Status = XdgRegistry::UpdateStatus;

struct DirectoryLock {
    int fd;
    ~DirectoryLock() { if (fd >= 0) close(fd); }
};

static bool same_object(const file_version_t &a, const file_version_t &b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

static bool same_version(const file_version_t &a, const file_version_t &b) {
    return !memcmp(&a, &b, sizeof(a));
}

bool XdgRegistry::AutostartEntry::same_profile(const AutostartEntry &other) const {
    return version && other.version && version->directory == other.version->directory &&
           same_version(version->profile->version, other.version->profile->version);
}

bool XdgRegistry::Version::require_profile(const Version &base) {
    if (!valid() || directory != base.directory || filename != base.filename ||
        ((parent.filesystem || base.parent.filesystem) && !same_object(parent, base.parent)) ||
        !same_version(profile, base.profile)) return false;
    guard_profile = true;
    return true;
}

bool XdgRegistry::Version::same_association(const Version &base) const {
    return valid() && directory == base.directory && filename == base.filename && mime == base.mime &&
           inherited == base.inherited && lines == base.lines && parent_lines == base.parent_lines &&
           handlers == base.handlers;
}

bool XdgRegistry::Version::stored_default(std::string &desktop) const {
    desktop.clear();
    if (lines.empty()) return true;
    auto defaults = lookup("[Default Applications]\n" + lines, mime).defaults;
    if (defaults.lines.size() != 1 || defaults.ids.size() != 1) return false;
    desktop = std::move(defaults.ids.front());
    return true;
}

static int named_version(const std::string &path, file_version_t &version) {
    if (!szpont_lversion(path.c_str(), &version)) return version.filesystem ? 0 : EIO;
    if (errno != ENOENT) return errno;
    version = {};
    return 0;
}

static int stage_text(std::string &temp, const std::string &data, file_version_t &staged) {
    if (data.size() > 4 * 1024 * 1024) return EFBIG;
    int fd = mkstemp(temp.data());
    if (fd < 0) return errno;
    int error = 0;
    for (size_t done = 0; done < data.size();) {
        ssize_t n = write(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = n ? errno : ENOSPC; break; }
        done += n;
    }
    if (!error && fsync(fd)) error = errno;
    if (fversion(fd, &staged) && !error) error = errno;
    if (close(fd) && !error) error = errno;
    return error;
}

struct Publication {
    Status status;
    int error;
    file_version_t parent{}, staged{};
    std::string pending_temp{};
};

// Observe both names in one stable epoch. A rename changes the directory's
// revision, but must preserve its identity and the entire staged file token.
enum class Visibility { Original, Installed, Conflict, Unknown };

static void discard_stage(int dir, const std::string &temp, const file_version_t &staged) {
    if (!staged.filesystem) return;
    auto epoch = szpont_tree_epoch();
    file_version_t parent{}, named{};
    if (!fversion(dir, &parent) && !named_version(temp, named) && same_version(named, staged))
        szpont_publish_sibling(temp.c_str(), nullptr, &staged, nullptr, &parent, epoch);
}

static Visibility observe_publication(int dir, const std::string &directory, const file_version_t &parent,
                                      const std::string &path, const file_version_t &original,
                                      const std::string &temp, const file_version_t &staged) {
    for (int i = 0; i < 3; ++i) {
        auto epoch = szpont_tree_epoch();
        file_version_t held{}, named{}, target{}, source{};
        if (fversion(dir, &held) || named_version(directory, named) || named_version(path, target) ||
            (staged.filesystem && named_version(temp, source)) || epoch != szpont_tree_epoch()) continue;
        if (!same_object(parent, held) || !same_version(held, named)) return Visibility::Conflict;
        if (same_version(target, staged)) {
            if (source.filesystem) return Visibility::Unknown;
            // Removal has no staged inode: require a directory mutation as well as absence.
            if (!staged.filesystem && held.changes == parent.changes) return Visibility::Unknown;
            return Visibility::Installed;
        }
        if (!same_version(target, original)) return Visibility::Conflict;
        if (same_version(source, staged)) return Visibility::Original;
        return Visibility::Unknown;
    }
    return Visibility::Unknown;
}

// Once the intent is visible, both the original writer and the next reader
// follow the same state machine. Never reconstruct a list from MIME keys.
static Publication finish_association(int dir, const std::string &directory, const AssociationJournal &intent,
                                      const file_version_t &record) {
    const auto journal = directory + AssociationJournal::name;
    const auto path = directory + "/" + intent.profile;
    const auto temp = directory + "/" + intent.sibling;
    bool prepared = false, synced = false;
    int failure = 0;
    for (int remaining = 8; remaining > 0; --remaining) {
        auto epoch = szpont_tree_epoch();
        file_version_t held{}, log{};
        if (fversion(dir, &held) || named_version(journal, log) || !same_version(record, log))
            return {Status::Indeterminate, ENOTRECOVERABLE};
        auto state = observe_publication(dir, directory, intent.parent, path, intent.original, temp, intent.staged);
        if (epoch != szpont_tree_epoch()) continue;
        if (state == Visibility::Conflict || state == Visibility::Unknown)
            return {Status::Indeterminate, ENOTRECOVERABLE};
        if (state == Visibility::Original) {
            if (synced || failure) return {Status::Indeterminate, failure ? failure : ENOTRECOVERABLE};
            if (!prepared) {
                // Persist both sibling names before consuming the staged file.
                if (fsync(dir)) return {Status::Indeterminate, errno};
                prepared = true;
                continue;
            }
            const auto *old = intent.original.filesystem ? &intent.original : nullptr;
            if (remaining == 1) break; // Reserve a pass to observe even a failed rename.
            if (szpont_publish_sibling(temp.c_str(), path.c_str(), &intent.staged, old, &held, epoch) && errno != EAGAIN)
                failure = errno;
            continue; // Even an error can mean the rename actually happened.
        }
        if (!synced) {
            if (fsync(dir)) return {Status::PublishedUnsynced, errno, intent.parent, intent.staged};
            synced = true;
            continue;
        }
        if (szpont_publish_sibling(journal.c_str(), nullptr, &record, nullptr, &held, epoch)) {
            if (errno == EAGAIN) continue;
            return {Status::PublishedUnsynced, errno, intent.parent, intent.staged};
        }
        if (fsync(dir)) return {Status::PublishedUnsynced, errno, intent.parent, intent.staged};
        return {Status::Published, 0, intent.parent, intent.staged};
    }
    return {synced ? Status::PublishedUnsynced : Status::Indeterminate, EAGAIN, intent.parent, intent.staged};
}

static Publication recover_locked(int dir, const std::string &directory) {
    const auto path = directory + AssociationJournal::name;
    file_version_t record{}, named{};
    if (int error = named_version(path, named)) return {Status::Indeterminate, error};
    if (!named.filesystem) return {Status::Unchanged, 0};
    struct stat st{};
    std::string bytes;
    AssociationJournal intent;
    if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
        (st.st_mode & 0022) || st.st_size > 512 || read_list(path, bytes, nullptr, &record) ||
        !same_version(record, named) || !intent.decode(bytes))
        return {Status::Indeterminate, ENOTRECOVERABLE};
    return finish_association(dir, directory, intent, record);
}

static int recover_associations(const std::string &directory, file_version_t &parent, bool read_only) {
    if (int error = named_version(directory, parent)) return error;
    if (!parent.filesystem) return 0;
    file_version_t record{};
    if (int error = named_version(directory + AssociationJournal::name, record)) return error;
    if (!record.filesystem) return 0;
    if (read_only) return ENOTRECOVERABLE;
    DirectoryLock dir{open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (dir.fd < 0 || flock(dir.fd, LOCK_EX)) return errno;
    file_version_t held{};
    if (fversion(dir.fd, &held) || !same_object(parent, held)) return ENOTRECOVERABLE;
    auto result = recover_locked(dir.fd, directory);
    if (result.status == Status::PublishedUnsynced) return EINPROGRESS;
    return result.error ? ENOTRECOVERABLE : 0;
}

bool XdgRegistry::valid_id(std::string_view id) {
    return !id.empty() && id.front() != '-' && id.front() != ' ' && id.back() != ' ' &&
           id.find_first_of("/;") == id.npos &&
           std::none_of(id.begin(), id.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

XdgRegistry::Result XdgRegistry::audit_defaults(const std::vector<std::string> &types, Audit &issues) {
    return inspect_defaults(types, issues, nullptr, true);
}

XdgRegistry::Result XdgRegistry::repair_defaults(const std::vector<std::string> &types,
                                                 const std::string &replacement, bool preview, Audit &issues) {
    return inspect_defaults(types, issues, &replacement, preview);
}

XdgRegistry::Result XdgRegistry::inspect_defaults(const std::vector<std::string> &types, Audit &issues,
                                                  const std::string *replacement, bool preview) {
    issues.clear();
    Result result;
    auto fail = [&](int error) {
        result.error = error;
        if (error == EAGAIN) result.status = Status::Conflict;
        return std::move(result);
    };
    const auto config = config_directory();
    if (config.empty() || types.empty() || (replacement && !replacement->empty() && !valid_id(*replacement)))
        return fail(EINVAL);
    const auto filename = mime_profiles().front();
    result.mime = filename;
    file_version_t parent{}, profile{};
    if (int error = recover_associations(config, parent, preview)) return fail(error);
    const auto path = config + "/" + filename;
    std::string data;
    int error = read_list(path, data, nullptr, &profile);
    if (error && error != ENOENT) return fail(error);

    Choices changes;
    Versions versions;
    Audit findings;
    const auto &supported = document_types();
    for (const auto &mime : types) {
        result.mime = mime;
        if (std::find(supported.begin(), supported.end(), mime) == supported.end()) return fail(EINVAL);
        auto [it, inserted] = versions.try_emplace(mime);
        if (!inserted) continue;
        auto &version = it->second;
        const auto local = lookup(data, mime).defaults;
        if (local.lines.empty()) continue;
        version.mime = mime;
        version.lines = local.extract(data);
        DefaultAudit row;
        row.mime = mime;
        constexpr std::string_view suffix = ".desktop";
        if (!version.stored_default(row.stored)) {
            row.issue = local.lines.size() > 1 || local.ids.size() > 1
                ? DefaultIssue::Ambiguous : DefaultIssue::InvalidValue;
            for (auto [pos, length] : local.lines) {
                auto line = data.substr(pos, length);
                if (pos != local.lines.front().first) row.stored += '\n';
                row.stored += trim(line.substr(line.find('=') + 1));
            }
        } else {
            const std::string_view id(row.stored);
            auto value = trim(version.lines.substr(version.lines.find('=') + 1));
            if (!value.empty() && value.back() == ';') value.pop_back();
            if (trim(value) != id || id.size() <= suffix.size() || id.substr(id.size() - suffix.size()) != suffix ||
                !valid_id(id.substr(0, id.size() - suffix.size()))) {
                row.issue = DefaultIssue::InvalidValue;
                row.stored = trim(version.lines.substr(version.lines.find('=') + 1));
            }
        }
        // Track only well-formed single IDs through the same precedence and
        // command checks used for opening documents. Lists still need ranking.
        const bool single = row.issue == DefaultIssue::MissingDesktop;
        auto apps = resolve(mime, &version, &error, &data, &row);
        if (error) return fail(error);
        if (single && version.has_local_default()) continue;
        if (replacement) {
            if (!replacement->empty() && std::none_of(apps.begin(), apps.end(), [&](const auto &app) {
                    return app.id == *replacement;
                })) return fail(ENOENT);
            version.parent = parent;
            version.profile = profile;
            version.guard_profile = true;
            changes.emplace(mime, *replacement);
        }
        findings.push_back(std::move(row));
    }
    result.mime = filename;
    file_version_t current{};
    if (int reason = named_version(path, current)) return fail(reason);
    if (!same_version(current, profile)) return fail(EAGAIN);
    issues = std::move(findings);
    if (!preview) return update_defaults(changes, versions);
    result.status = Status::Unchanged;
    return result;
}

// A null replacement is a guarded unlink. Journal the staged inode only once,
// even if an unrelated tree mutation invalidates the inherited-layer check.
static Publication publish_list(DirectoryLock &dir, const std::string &directory, const std::string &filename,
                                const file_version_t &original, const std::string *replacement,
                                const std::function<int()> &validate, const XdgRegistry::BeforeDefaults &before = {},
                                const file_version_t &expected_parent = {},
                                const XdgRegistry::BeforeAutostart &startup = {}, bool standalone = false) {
    if (!replacement && !original.filesystem) return {Status::Failed, EINVAL};
    auto path = directory + "/" + filename;
    auto temp = directory + "/.xdg-XXXXXX";
    file_version_t parent{}, staged{};
    if (fversion(dir.fd, &parent)) return {Status::Failed, errno};
    if (expected_parent.filesystem && !same_object(parent, expected_parent)) return {Status::Conflict, EAGAIN};
    int error = replacement ? stage_text(temp, *replacement, staged) : 0;
    // Keep a removed mask as an identifiable sibling until the account commit.
    const bool park = startup && !replacement;
    if (park) {
        unsigned char random[6];
        if (getentropy(random, sizeof(random))) return {Status::Failed, errno};
        for (size_t i = 0; i < sizeof(random); ++i)
            temp[temp.size() - 6 + i] = "0123456789abcdef"[random[i] & 15];
        file_version_t existing{};
        error = named_version(temp, existing);
        if (!error && existing.filesystem) error = EAGAIN;
    }
    if (!error && startup) error = startup({path, temp, parent, original, staged}, replacement);
    if (!error && before) error = before(path, staged);
    AssociationJournal intent;
    file_version_t record{};
    auto draft = directory + "/.xdg-log-XXXXXX";
    if (!error && standalone) {
        intent = {parent, original, staged, filename, temp.substr(directory.size() + 1)};
        error = stage_text(draft, intent.encode(), record);
    }
    for (int attempt = 0; !error && attempt < 3; ++attempt) {
        auto epoch = szpont_tree_epoch();
        file_version_t named{}, target{};
        if (fversion(dir.fd, &parent)) { error = errno; break; }
        error = named_version(directory, named);
        if (!error && !same_version(parent, named)) error = EAGAIN;
        if (!error) error = named_version(path, target);
        if (!error && !same_version(target, original)) error = EAGAIN;
        if (!error && standalone) {
            file_version_t source{};
            error = named_version(temp, source);
            if (!error && !same_version(source, staged)) error = EAGAIN;
        }
        if (!error && validate) error = validate();
        if (error) break;
        if (standalone) {
            // Commit the decision at the epoch of the final inherited-layer
            // and selection checks. The log itself is published no-replace.
            auto journal = directory + AssociationJournal::name;
            if (!szpont_publish_sibling(draft.c_str(), journal.c_str(), &record, nullptr, &parent, epoch))
                return finish_association(dir.fd, directory, intent, record);
            int reason = errno;
            auto state = observe_publication(dir.fd, directory, parent, journal, {}, draft, record);
            if (state == Visibility::Installed) return finish_association(dir.fd, directory, intent, record);
            if (state != Visibility::Original) return {Status::Indeterminate, ENOTRECOVERABLE};
            if (reason != EAGAIN || attempt == 2) error = reason;
            continue;
        }
        const auto *old = original.filesystem ? &original : nullptr;
        int rc = replacement ? szpont_publish_sibling(temp.c_str(), path.c_str(), &staged, old, &parent, epoch)
                             : szpont_publish_sibling(path.c_str(), park ? temp.c_str() : nullptr, old, nullptr, &parent, epoch);
        int reason = rc ? errno : 0;
        auto observe = [&] {
            return park ? observe_publication(dir.fd, directory, parent, temp, {}, path, original)
                        : observe_publication(dir.fd, directory, parent, path, original, temp, staged);
        };
        auto state = observe();
        if (startup && state == Visibility::Unknown) state = observe();
        if (state == Visibility::Installed) {
            error = fsync(dir.fd) ? errno : 0;
            if (startup && error && observe() == Visibility::Installed && !fsync(dir.fd)) error = 0;
            if (close(dir.fd) && !error) error = errno;
            dir.fd = -1;
            return {error ? Status::PublishedUnsynced : Status::Published, error, parent, staged};
        }
        if (state == Visibility::Unknown)
            return {Status::Indeterminate, reason && reason != EAGAIN ? reason : EIO, parent, staged, temp};
        if (state == Visibility::Conflict || !rc) { error = EAGAIN; break; }
        // Only an intact source and the exact old destination permit retry.
        if (reason != EAGAIN || attempt == 2) error = reason == EEXIST ? EAGAIN : reason;
    }
    discard_stage(dir.fd, draft, record);
    discard_stage(dir.fd, temp, staged);
    return {error == EAGAIN ? Status::Conflict : Status::Failed, error};
}

static int open_config(const std::string &config, bool private_path = false) {
    for (size_t end = 1; end <= config.size(); ++end) {
        if (end != config.size() && config[end] != '/') continue;
        auto part = config.substr(0, end);
        struct stat st{};
        if ((private_path ? lstat : stat)(part.c_str(), &st)) {
            if (errno != ENOENT || (mkdir(part.c_str(), 0700) && errno != EEXIST)) return -1;
            if (private_path && lstat(part.c_str(), &st)) return -1;
        }
        if (private_path && (!S_ISDIR(st.st_mode) || part.substr(part.rfind('/') + 1) == "..")) {
            errno = EINVAL;
            return -1;
        }
    }
    return open(config.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

static bool same_startup_file(const StartupFile &a, const StartupFile &b) {
    return a.path == b.path && a.data == b.data && a.writable == b.writable &&
           !memcmp(&a.version, &b.version, sizeof(a.version));
}

static bool startup_matches(const XdgRegistry::AutostartVersion &base, int dir) {
    struct stat st{};
    if (startup_directory() != base.directory || fstat(dir, &st) || st.st_uid != geteuid()) return false;
    struct stat standard{};
    if (!stat("/etc/xdg/autostart", &standard) && standard.st_dev == st.st_dev && standard.st_ino == st.st_ino)
        return false;
    StartupFile local, system;
    startup_file(base.directory + "/" + base.filename, local);
    if (!same_startup_file(local, base.local)) return false;
    for (const auto &root : system_startup_dirs()) {
        struct stat other{};
        if (!stat(root.c_str(), &other) && other.st_dev == st.st_dev && other.st_ino == st.st_ino) return false;
        if (system.path.empty()) startup_file(root + "/" + base.filename, system);
    }
    return same_startup_file(system, base.system);
}

int XdgRegistry::update_schedules(const ScheduleEdits &edits, const BeforeAutostart &before) {
    if (edits.empty()) return 0;
    if (!before || !edits.front().first || !edits.front().first->version) return EINVAL;
    const auto &base = *edits.front().first->version;
    auto profile = *base.profile;
    for (auto [entry, schedule] : edits) {
        if (!entry || !entry->version || !entry->editable || !schedule.valid() ||
            !AutostartProfile::valid_id(entry->app.id)) return EINVAL;
        const auto &version = *entry->version;
        if (version.directory != base.directory || version.filename != entry->app.id + ".desktop" ||
            !same_version(version.profile->version, profile.version)) return EAGAIN;
        if (schedule == version.inherited) profile.rows.erase(entry->app.id);
        else profile.rows[entry->app.id] = schedule;
    }
    auto data = profile.encode();
    if (data.empty()) return EFBIG;
    DirectoryLock dir{base.parent.filesystem
        ? open(base.directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)
        : open_config(base.directory, true)};
    if (dir.fd < 0 || flock(dir.fd, LOCK_EX | LOCK_NB)) return errno;
    auto validate = [&] {
        for (const auto &edit : edits)
            if (!startup_matches(*edit.first->version, dir.fd)) return int(EAGAIN);
        return 0;
    };
    if (validate()) return EAGAIN;
    return publish_list(dir, base.directory, AutostartProfile::filename, profile.version, &data,
                        validate, {}, base.parent, before).error;
}

int XdgRegistry::update_autostart(const AutostartEntry &entry, bool enable, const BeforeAutostart &before) {
    if (!entry.version || !before) return EINVAL;
    auto base = entry.version;
    const auto &local = base->local;
    // A missing executable prevents launching now, but is not a persistent
    // opt-out. Allow only disabling it, with the usual source and owner checks.
    const auto &effective = entry.user ? local : base->system;
    bool unavailable = !enable && !entry.app.hidden && !base->directory.empty() &&
        (!entry.user || local.writable) && effective.section &&
        (effective.reason == "TryExec unavailable" || effective.reason == "Invalid or unavailable Exec");
    if (!entry.editable && !unavailable) return EINVAL;
    if (!unavailable && entry.active() == enable) return 0;
    bool managed = local.data == startup_mask;
    bool remove = enable && managed;
    const auto &source = entry.user && !managed ? local : base->system;
    auto data = !entry.user && !enable ? startup_mask :
                startup_hidden(source, !enable, base->inherited_keys);
    if (data.size() > 4 * 1024 * 1024) return EFBIG;
    DirectoryLock dir{base->parent.filesystem
        ? open(base->directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)
        : open_config(base->directory, true)};
    if (dir.fd < 0 && (errno == ENOENT || errno == ENOTDIR || errno == ELOOP)) return EAGAIN;
    if (dir.fd < 0 || flock(dir.fd, LOCK_EX | LOCK_NB)) return errno;
    auto validate = [&] { return startup_matches(*base, dir.fd) ? 0 : EAGAIN; };
    if (validate()) return EAGAIN;
    auto result = publish_list(dir, base->directory, base->filename, local.version, remove ? nullptr : &data,
                               validate, {}, base->parent, before);
    return result.error;
}

XdgRegistry::Result XdgRegistry::transact(const Choices &choices, const Versions &base,
                                          const BeforeDefaults &on_staged, const std::function<int()> &check) {
    Result result;
    if (choices.empty()) {
        result.status = UpdateStatus::Unchanged;
        return result;
    }
    auto fail = [&](int error) {
        result.error = error;
        return std::move(result);
    };
    const auto &types = document_types();
    auto config = config_directory();
    if (config.empty()) return fail(EINVAL);
    for (const auto &[mime, id] : choices) {
        result.mime = mime;
        auto expected = base.find(mime);
        if (std::find(types.begin(), types.end(), mime) == types.end() || expected == base.end() ||
            expected->second.directory != config || expected->second.mime != mime) return fail(EINVAL);
        if (id.empty()) continue;
        if (trim(id) != id || id.find_first_of(";\r\n/") != std::string::npos) return fail(EINVAL);
    }
    result.mime.clear();
    // The directory inode survives rename. Hold it through the durability barrier.
    DirectoryLock dir{open_config(config, true)};
    if (dir.fd < 0 || flock(dir.fd, LOCK_EX)) return fail(errno);
    auto pending = recover_locked(dir.fd, config);
    if (pending.error) {
        // A previous writer's publication is never part of this caller's undo.
        if (!on_staged) result.status = Status::Indeterminate;
        return fail(pending.status == Status::PublishedUnsynced ? EINPROGRESS : ENOTRECOVERABLE);
    }
    file_version_t held{};
    if (fversion(dir.fd, &held)) return fail(errno);
    const auto filename = mime_profiles().front();
    auto publication_error = [&](int error, const std::string &mime) {
        if (error == EAGAIN) {
            result.mime = mime;
            result.status = UpdateStatus::Conflict;
            close(dir.fd);
            dir.fd = -1;
            read_version(mime, result.current);
        }
        return fail(error);
    };
    result.directory = config;
    result.filename = filename;
    auto &original = result.original;
    auto &snapshot = result.previous;
    Versions changed;
    int load = read_list(config + "/" + filename, original, nullptr, &snapshot);
    if (load && load != ENOENT) return publication_error(load, choices.begin()->first);
    std::string data = original;
    for (const auto &[mime, id] : choices) {
        Version current;
        int error = 0;
        auto apps = resolve(mime, &current, &error, &original);
        if (error) return fail(error);
        const auto &expected = base.at(mime);
        current.parent = held;
        current.profile = snapshot;
        if ((expected.parent.filesystem && !same_object(expected.parent, held)) ||
            (expected.guard_profile && !same_version(snapshot, expected.profile)) ||
            current.directory != config || current.filename != filename || !current.same_association(expected)) {
            result.mime = mime;
            result.current = std::move(current);
            result.status = UpdateStatus::Conflict;
            return fail(EAGAIN);
        }
        if (!id.empty() && std::none_of(apps.begin(), apps.end(), [&](const auto &app) { return app.id == id; })) {
            result.mime = mime;
            return fail(ENOENT);
        }
        std::string lines = id.empty() ? "" : mime + "=" + id + ".desktop;\n";
        if (current.lines == lines) continue;
        replace_association(data, mime, lines);
        changed.emplace(mime, std::move(current));
    }
    if (data == original) result.status = UpdateStatus::Unchanged;
    else {
        std::string conflict = changed.begin()->first;
        auto validate = [&]() -> int {
            for (const auto &[mime, before] : changed) {
                conflict = mime;
                int error = 0;
                Version after;
                auto apps = resolve(mime, &after, &error, &data);
                if (error) return error;
                if (after.directory != config || after.filename != filename || after.inherited != before.inherited)
                    return EAGAIN;
                const auto &id = choices.at(mime);
                if (!id.empty() && (apps.empty() || apps.front().id != id)) return EAGAIN;
            }
            return check ? check() : 0;
        };
        auto publication = publish_list(dir, config, filename, snapshot, &data, validate, on_staged, held, {}, !on_staged);
        if (publication.status == Status::Conflict) return publication_error(EAGAIN, conflict);
        result.status = publication.status;
        result.error = publication.error;
        result.parent = publication.parent;
        result.staged = publication.staged;
        result.pending_temp = std::move(publication.pending_temp);
    }
    return result;
}

std::string XdgRegistry::defaults_path() {
    return config_directory() + "/" + mime_profiles().front();
}

XdgRegistry::Result XdgRegistry::update_defaults(const Choices &choices, const Versions &base,
                                                 const BeforeDefaults &before) {
    return transact(choices, base, before);
}

XdgRegistry::Result XdgRegistry::update_checked_defaults(const Choices &choices, const Versions &base,
                                                         const std::function<int()> &check) {
    return transact(choices, base, {}, check);
}

XdgRegistry::Result XdgRegistry::rollback_defaults(const Result &published) {
    if (!published.staged.filesystem || (published.status != Status::Published &&
        published.status != Status::PublishedUnsynced && published.status != Status::Indeterminate)) {
        Result invalid;
        invalid.error = EINVAL;
        return invalid;
    }
    // Restore the exact preimage (including absence), only while the complete
    // published revision is still ours. Equal MIME lines are not proof of ownership.
    Result result;
    DirectoryLock dir{open(published.directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (dir.fd < 0 || flock(dir.fd, LOCK_EX)) {
        result.error = errno;
        return result;
    }
    // A rollback must not leave a live forward intent targeting the restored list.
    auto pending = recover_locked(dir.fd, published.directory);
    if (pending.error) {
        result.status = Status::Indeterminate;
        result.error = pending.status == Status::PublishedUnsynced ? EINPROGRESS : ENOTRECOVERABLE;
        return result;
    }
    if (published.status == Status::Indeterminate) {
        auto state = observe_publication(dir.fd, published.directory, published.parent,
                                         published.directory + "/" + published.filename, published.previous,
                                         published.pending_temp, published.staged);
        if (state == Visibility::Original) {
            discard_stage(dir.fd, published.pending_temp, published.staged);
            result.status = Status::Unchanged;
            return result;
        }
        if (state != Visibility::Installed) {
            result.status = state == Visibility::Conflict ? Status::Conflict : Status::Indeterminate;
            result.error = state == Visibility::Conflict ? EAGAIN : EIO;
            return result;
        }
    }
    auto restored = publish_list(dir, published.directory, published.filename, published.staged,
                                 published.previous.filesystem ? &published.original : nullptr, {}, {}, published.parent);
    result.status = restored.status;
    result.error = restored.error;
    return result;
}

static bool update_default(const std::string &mime, const std::string &id) {
    XdgRegistry::Version version;
    if (int error = XdgRegistry::read_version(mime, version)) { errno = error; return false; }
    auto result = XdgRegistry::update_defaults({{mime, id}}, {{mime, version}});
    errno = result.error;
    return !result.error;
}

bool XdgRegistry::set_default(const std::string &mime, const std::string &id) {
    if (id.empty()) {
        errno = EINVAL;
        return false;
    }
    return update_default(mime, id);
}

bool XdgRegistry::reset_default(const std::string &mime) {
    return update_default(mime, {});
}

const XdgApp *XdgRegistry::find_by_id(const std::vector<XdgApp> &apps, const std::string &id) {
    const XdgApp *alias = nullptr;
    for (const auto &app : apps) {
        if (app.id == id) return &app;
        if (!alias && !id.empty() && app.startup_class == id) alias = &app;
    }
    return alias;
}

const XdgAction *XdgApp::find_action(const std::string &action_id) const {
    for (const auto &action : actions) if (action.id == action_id) return &action;
    return nullptr;
}

static pid_t launch_checked(std::vector<std::string> args, const std::string &directory, XdgApp::LaunchMode mode,
                            SzpontUI::X11Startup *startup, const DocumentLaunch::File *guard,
                            size_t guard_count = 1, int input = -1, int completion = -1);

static bool nano_entry(const XdgApp &app) {
    return app.id == "nano" && app.desktop_file == "/usr/share/applications/nano.desktop" &&
           app.application_dir == "/usr/share/applications" && app.terminal && app.exec == "/bin/nano %f" &&
           app.try_exec == "/bin/nano" && app.path.empty();
}

static const char *nano_error(int error) {
    if (error == EILSEQ) return "nano requires UTF-8 text; for other encodings use SzpontEdit (xdg-open --app szpontedit)";
    if (error == ECANCELED) return "document or parent directory changed before launching nano; retry with the current file";
    return strerror(error);
}

// The path must be canonical before taking either version. In particular,
// a root-level file has "/" as its parent rather than the empty pathname.
static bool snapshot_document(XdgCli::Document &doc) {
    char absolute[PATH_MAX];
    if (!realpath(doc.operand.c_str(), absolute)) return false;
    doc.path = absolute;
    auto slash = doc.path.rfind('/');
    doc.parent = doc.path.substr(0, slash ? slash : 1);
    return !szpont_lversion(doc.parent.c_str(), &doc.directory) && !szpont_lversion(absolute, &doc.version);
}

static bool native_file_manager(const XdgApp &app) {
    return !app.terminal && app.id == "szponter" && app.exec == "/usr/bin/szponter %F";
}

static pid_t launch_entry(const XdgApp &app, const std::string &terminal_bin, const std::vector<std::string> &documents,
                          const std::string &directory, const XdgAction *action,
                          XdgApp::LaunchMode mode = XdgApp::LaunchMode::Inherit,
                          SzpontUI::X11Startup *startup = nullptr,
                          const std::vector<DocumentLaunch::File> *approved = nullptr, int completion = -1) {
    auto args = arguments(app, documents, false, action);
    if (args.empty()) { errno = EINVAL; return -1; }
    const auto receiver = app.document_receiver();
    if (completion >= 0 && (receiver != XdgApp::Receiver::Nano || documents.size() != 1)) {
        errno = EINVAL;
        return -1;
    }
    DocumentLaunch::File snapshot;
    const DocumentLaunch::File *guard = nullptr;
    if (!documents.empty() && nano_entry(app)) {
        // Never downgrade a disappeared or redirected system entry to an
        // unchecked external launch after the chooser has resolved it.
        if (receiver != XdgApp::Receiver::Nano) { errno = ECANCELED; return -1; }
        if (documents.size() != 1 || args.size() != 2 || args.back() != documents.front()) {
            errno = EINVAL;
            return -1;
        }
        XdgCli::Document doc("nano");
        if (approved) {
            guard = &approved->front();
            if (guard->path.front() != '/' || guard->path.back() == '/' ||
                !guard->version.filesystem || !guard->parent.filesystem) { errno = EINVAL; return -1; }
            doc.operand = doc.path = guard->path;
            const auto slash = doc.path.rfind('/');
            doc.parent = doc.path.substr(0, slash ? slash : 1);
            doc.version = guard->version;
            doc.directory = guard->parent;
        } else {
            // Plain launch() has no prior approval. Resolve relative names in
            // the working directory the terminal would have inherited.
            doc.operand = documents.front();
            if (doc.operand.front() != '/' && !directory.empty()) doc.operand = directory + "/" + doc.operand;
            if (!snapshot_document(doc)) return -1;
            snapshot = {doc.path, doc.version, doc.directory};
            guard = &snapshot;
            args.back() = doc.path;
        }
        if (!doc.require_utf8()) return -1;
    }
    const bool positions = approved && !approved->empty() && approved->front().line &&
                           (approved->size() > 1 || approved->front().needs_position_metadata()) &&
                           receiver == XdgApp::Receiver::Editor && mode == XdgApp::LaunchMode::Detached;
    if (positions) {
        args = {"/usr/bin/szpontedit", "--positions0-from=-"};
    } else if (approved) {
        // %f consumes one worksheet or working copy. Never attach a collection to
        // an argv that expanded only its first path.
        if (receiver == XdgApp::Receiver::Calculator &&
            (approved->size() != 1 || args.size() != 2 || args.back() != approved->front().path)) {
            errno = EINVAL;
            return -1;
        }
        for (const auto &file : *approved) {
            if (!file.line && !file.column) continue;
            if (approved->size() != 1 || !file.line || !file.column || file.line > LONG_MAX || file.column > LONG_MAX) {
                errno = EINVAL;
                return -1;
            }
            if (!guard && receiver != XdgApp::Receiver::Editor) { errno = ENOTSUP; return -1; }
            args.insert(args.begin() + 1, "+" + std::to_string(file.line) + (guard ? "," : ":") + std::to_string(file.column));
        }
        if (!guard && (receiver != XdgApp::Receiver::External || native_file_manager(app)) &&
            !DocumentLaunch::attach(args, *approved)) return -1;
    }
    if (!app.try_exec.empty() && !executable(app.try_exec)) { errno = ENOENT; return -1; }
    // A desktop entry's Path is authoritative; callers only provide a fallback.
    const auto &cwd = app.path.empty() ? directory : app.path;
    if (app.terminal) {
        // The exec status pipe covers the emulator, not its eventual PTY child.
        if (terminal_bin.empty() || !valid_command(args, cwd)) { errno = ENOENT; return -1; }
        args.insert(args.begin(), {terminal_bin, "-e"});
        if (completion >= 0 && terminal_bin == XdgApp::default_terminal)
            args.insert(args.begin() + 1, {"--nano-completion-fd", std::to_string(completion)});
    }
    SzpontUI::X11Startup local;
    if (!startup) startup = &local;
    startup->wm_class = app.terminal ? terminal_bin.substr(terminal_bin.find_last_of('/') + 1) : app.startup_class;
    if (positions) {
        int input = OpenPositionBatch::input(*approved);
        if (input < 0) return -1;
        auto pid = launch_checked(std::move(args), cwd, mode, startup, approved->data(), approved->size(), input);
        int error = errno;
        close(input);
        errno = error;
        return pid;
    }
    const bool native = terminal_bin == XdgApp::default_terminal;
    auto pid = launch_checked(std::move(args), cwd, mode, startup, guard, 1, -1, native ? completion : -1);
    if (pid > 0 && completion >= 0 && !native) NanoCompletion::send(completion, NanoCompletion::Manual);
    if (pid < 0 && guard && errno == ECANCELED) {
        fprintf(stderr, "nano: %s: %s\n", guard->path.c_str(), nano_error(ECANCELED));
        errno = ECANCELED;
    }
    return pid;
}

pid_t XdgApp::launch_desktop(const std::string &terminal_bin, const std::string &action_id,
                             SzpontUI::X11Startup &startup) const {
    auto *action = action_id.empty() ? nullptr : find_action(action_id);
    if (!action_id.empty() && !action) { errno = ENOENT; return -1; }
    return launch_entry(*this, terminal_bin, {}, {}, action, LaunchMode::Inherit, &startup);
}

pid_t XdgApp::launch_action(const std::string &action_id, const std::string &terminal_bin) const {
    auto *action = find_action(action_id);
    if (!action) { errno = ENOENT; return -1; }
    return launch_entry(*this, terminal_bin, {}, {}, action);
}

pid_t XdgApp::launch(const std::string &terminal_bin, const std::string &document,
                     const std::string &directory) const {
    if (document.empty()) return launch_entry(*this, terminal_bin, {}, directory, nullptr);
    return launch_entry(*this, terminal_bin, {document}, directory, nullptr);
}

XdgApp::Receiver XdgApp::document_receiver() const {
    if (!terminal && id == "szpontedit" && exec == "/usr/bin/szpontedit -- %F") return Receiver::Editor;
    if (!terminal && id == "szpontview" && exec == "/usr/bin/szpontview %F") return Receiver::Viewer;
    if (!terminal && id == "szpontcalc" && exec == "/usr/bin/szpontcalc %f") return Receiver::Calculator;
    if (nano_entry(*this)) {
        char resolved[PATH_MAX];
        if (realpath(desktop_file.c_str(), resolved) && desktop_file == resolved) return Receiver::Nano;
    }
    return Receiver::External;
}

XdgApp::PositionFormat XdgApp::position_format() const {
    const auto receiver = document_receiver();
    if (receiver == Receiver::Editor) return PositionFormat::SzpontEdit;
    if (receiver == Receiver::Nano) return PositionFormat::Nano;
    return PositionFormat::Unsupported;
}

size_t XdgApp::document_batch_size() const {
    const auto receiver = document_receiver();
    if (receiver == Receiver::Nano || receiver == Receiver::Calculator) return 1;
    if (receiver != Receiver::External || native_file_manager(*this)) return DocumentLaunch::limit;
    bool multiple = false;
    auto args = arguments(*this, {}, true, nullptr, &multiple);
    // SzpontOS ELF_MAX_ARGS includes argv[0] and the terminal wrapper.
    size_t fixed = args.size() + (terminal ? 2 : 0);
    if (args.empty() || fixed >= 128) return 0;
    return multiple ? 128 - fixed : 1;
}

pid_t XdgApp::launch_documents(const std::vector<DocumentLaunch::File> &documents, const std::string &terminal_bin,
                               const std::string &directory, LaunchMode mode, int nano_completion) const {
    if (documents.empty()) { errno = EINVAL; return -1; }
    std::vector<std::string> paths;
    for (const auto &document : documents) paths.push_back(document.path);
    return launch_entry(*this, terminal_bin, paths, directory, nullptr, mode, nullptr, &documents, nano_completion);
}

static int detach_terminal() {
    if (setsid() < 0) return errno;
    int fd = open("/dev/null", O_RDWR);
    if (fd < 0) return errno;
    for (int target = STDIN_FILENO; target <= STDERR_FILENO; ++target) {
        if (fd != target && dup2(fd, target) < 0) return errno;
    }
    if (fd > STDERR_FILENO) close(fd);
    return 0;
}

pid_t XdgApp::launch_command(std::vector<std::string> args, const std::string &directory, LaunchMode mode,
                             SzpontUI::X11Startup *startup) {
    return launch_checked(std::move(args), directory, mode, startup, nullptr);
}

static int read_launch_profile(const char *home, int dir, session_settings_t &settings) {
    // A crashed writer releases its lock but may still have published a
    // reversible session.conf. Cover the journal probe and read with one revision.
    file_version_t before{}, after{};
    struct stat journal{};
    if (fversion(dir, &before)) return errno;
    if (!fstatat(dir, ".settings.journal", &journal, AT_SYMLINK_NOFOLLOW)) return EBUSY;
    if (errno != ENOENT) return errno;

    session_update_t profile;
    if (session_begin_profile(home, dir, &profile, &settings) ||
        session_check_profile(&profile, &profile.base) || fversion(dir, &after))
        return errno == ENOENT ? EAGAIN : errno;
    if (!session_same_version(&before, &profile.parent) || !session_same_version(&before, &after))
        return EAGAIN;
    if (!profile.base.filesystem) settings = session_system_settings();
    return 0;
}

static int desktop_launch_settings(Display *display, session_settings_t &settings) {
    using SzpontSession::ActiveProfile;
    // Only the WM supplies its own startup connection. Other callers may be
    // workers or standalone xdg-open; never borrow the UI singleton's display.
    std::unique_ptr<Display, decltype(&XCloseDisplay)> connection(
        display ? nullptr : XOpenDisplay(nullptr), XCloseDisplay);
    if (!display) display = connection.get();
    if (!display) return ENOTCONN;

    Atom atom = XInternAtom(display, SzpontSession::activation_atom, True);
    if (!atom) return ENOTCONN;
    const auto owner = XGetSelectionOwner(display, atom);
    if (!owner) return ENOTCONN;
    ActiveProfile report{};
    Atom type{};
    int format{};
    unsigned long count{}, tail{};
    unsigned char *data{};
    bool ok = XGetWindowProperty(display, DefaultRootWindow(display), atom, 0, (sizeof(report) + 3) / 4,
                                 False, atom, &type, &format, &count, &tail, &data) == Success &&
              type == atom && format == 8 && count == sizeof(report) && !tail && data;
    if (ok) memcpy(&report, data, sizeof(report));
    if (data) XFree(data);
    if (!ok || !report.valid() || report.owner != owner) return EPROTO;
    if (XGetSelectionOwner(display, atom) != owner) return EAGAIN;

    // A property read is atomic. Remember its revision only to reject rollback
    // or conflicting reports, never as a fallback if the desktop disappears.
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    static ActiveProfile last{};
    pthread_mutex_lock(&mutex);
    bool stale = last.session == report.session && last.uid == report.uid &&
                 (last.owner != report.owner || report.sequence < last.sequence ||
                  (report.sequence == last.sequence && memcmp(&last, &report, sizeof(report))));
    if (!stale) memcpy(&last, &report, sizeof(report));
    pthread_mutex_unlock(&mutex);
    if (stale) return EAGAIN;
    // Rejected and Restored still describe the previous active values when
    // known. valid() excludes RestoreFailed with a purported known profile.
    if (!report.known) return EIO;
    settings = report.values;
    return 0;
}

static int launch_settings(Display *display, session_settings_t &settings) {
    if (session_system_only()) {
        settings = session_system_settings();
        return 0;
    }
    if (getuid() != geteuid() || getgid() != getegid()) return EACCES;
    if (getenv(SzpontSession::activation_env)) return desktop_launch_settings(display, settings);
    const char *path = getenv("HOME");
    const std::string home = path ? path : "";
    // Bound the wait on interactive launchers and never sleep holding the lock.
    for (int attempt = 0; ; ++attempt) {
        int dir = session_lock_profile(home.c_str(), LOCK_SH);
        int error = errno;
        if (dir >= 0) {
            error = read_launch_profile(home.c_str(), dir, settings);
            if (close(dir)) return errno;
        } else if (error == ENOENT) {
            settings = session_system_settings();
            return 0;
        }
        if (error != EAGAIN && error != EBUSY && error != EINTR) return error;
        if (attempt == 4) return EBUSY;
        if (usleep(25000) && errno != EINTR) return errno;
    }
}

static bool replaced_launch_variable(std::string_view entry) {
    // Mirror export_session_settings without mutating the launcher's locale.
    static constexpr std::string_view names[] = {
        "DESKTOP_STARTUP_ID", "LANG", "TZ", "XKB_DEFAULT_LAYOUT", "LANGUAGE",
        "LC_ALL", "LC_CTYPE", "LC_NUMERIC", "LC_TIME", "LC_COLLATE", "LC_MONETARY", "LC_MESSAGES",
        "LC_PAPER", "LC_NAME", "LC_ADDRESS", "LC_TELEPHONE", "LC_MEASUREMENT", "LC_IDENTIFICATION"
    };
    auto name = entry.substr(0, entry.find('='));
    for (auto key : names) if (name == key) return true;
    return false;
}

static pid_t launch_checked(std::vector<std::string> args, const std::string &directory, XdgApp::LaunchMode mode,
                            SzpontUI::X11Startup *startup, const DocumentLaunch::File *guard,
                            size_t guard_count, int input, int completion) {
    using LaunchMode = XdgApp::LaunchMode;
    if (args.empty() || args.front().empty()) { errno = EINVAL; return -1; }
    if (args.size() > 128) { errno = E2BIG; return -1; }
    for (const auto &arg : args) {
        if (arg.size() >= 4096) { errno = E2BIG; return -1; }
        if (arg.find('\0') != arg.npos) { errno = EINVAL; return -1; }
    }
    std::vector<std::string> parents;
    for (size_t i = 0; guard && i < guard_count; ++i) {
        const auto slash = guard[i].path.rfind('/');
        parents.push_back(guard[i].path.substr(0, slash ? slash : 1));
    }
    if (!valid_command(args, directory)) { errno = ENOENT; return -1; }
    std::vector<char *> argv;
    for (auto &arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    SzpontUI::X11Startup local;
    if (!startup) startup = &local;
    startup->id.clear();
    if (startup->wm_class.empty()) startup->wm_class = args.front().substr(args.front().find_last_of('/') + 1);
    session_settings_t settings{};
    if (int error = launch_settings(startup->display, settings)) { errno = error; return -1; }
    session_apply_overrides(&settings);
    // Finish owning all strings before taking pointers, including short strings
    // stored inline. Only the PID-dependent startup ID is filled after fork.
    std::vector<std::string> inherited;
    for (auto p = environ; p && *p; ++p)
        if (!replaced_launch_variable(*p)) inherited.emplace_back(*p);
    constexpr char key[] = "DESKTOP_STARTUP_ID=";
    char variable[128] = "DESKTOP_STARTUP_ID=";
    std::vector<char *> env;
    env.reserve(inherited.size() + 5);
    for (auto &entry : inherited) env.push_back(entry.data());
    env.insert(env.end(), {settings.lang, settings.zone, settings.layout, nullptr, nullptr});

    // EOF confirms exec closed the writer; a failed child sends its errno instead.
    int report[2];
    if (pipe2(report, O_CLOEXEC) < 0) return -1;
    // A caller may have closed standard streams. Keep the status writer out
    // of the range replaced by dup2, even in that case.
    if (mode == LaunchMode::Detached && report[1] <= STDERR_FILENO) {
        int writer = fcntl(report[1], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        int error = errno;
        close(report[1]);
        if (writer < 0) { close(report[0]); errno = error; return -1; }
        report[1] = writer;
    }
    int token[2];
    if (startup->interactive && pipe2(token, O_CLOEXEC) < 0) {
        int error = errno;
        close(report[0]); close(report[1]);
        errno = error;
        return -1;
    }
    errno = 0;
    pid_t pid = fork();
    if (pid == 0) {
        close(report[0]);
        int error = 0;
        if (startup->interactive) {
            close(token[1]);
            ssize_t n;
            auto value = variable + sizeof(key) - 1;
            do { n = read(token[0], value, sizeof(variable) - sizeof(key) + 1); } while (n < 0 && errno == EINTR);
            close(token[0]);
            if (n <= 0 || value[n - 1]) error = EIO;
            else if (*value) env[env.size() - 2] = variable;
        }
        environ = env.data();
        if (mode == LaunchMode::Detached) {
            if (!error) error = detach_terminal();
            if (!error && input >= 0 && dup2(input, STDIN_FILENO) < 0) error = errno;
        } else setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        if (!error && completion >= 0 && fcntl(completion, F_SETFD, 0) < 0) error = errno;
        if (!error && !directory.empty() && chdir(directory.c_str()) < 0) error = errno;
        // Check every snapshot just before exec, including legacy streams
        // and nano launches which cannot repeat the check in the receiver.
        for (size_t i = 0; !error && i < parents.size(); ++i) {
            file_version_t dir{}, file{};
            if (szpont_lversion(parents[i].c_str(), &dir) || !DocumentLaunch::same_object(guard[i].parent, dir) ||
                szpont_lversion(guard[i].path.c_str(), &file) || !DocumentLaunch::same_object(guard[i].version, file) ||
                guard[i].version.changes != file.changes) error = ECANCELED;
        }
        if (!error) {
            errno = 0;
            int rc = execvp(argv.front(), argv.data());
            error = errno ? errno : -rc;
        }
        while (write(report[1], &error, sizeof(error)) < 0 && errno == EINTR) {}
        _exit(127);
    }
    // SzpontOS libc can return the negative syscall error directly.
    int error = errno ? errno : -pid;
    close(report[1]);
    if (startup->interactive) {
        if (pid > 0) {
            startup->announce(pid, args.front());
            // One atomic pipe write. Keep our reader until done even if the child exits early.
            while (write(token[1], startup->id.c_str(), startup->id.size() + 1) < 0 && errno == EINTR) {}
        }
        close(token[0]); close(token[1]);
    }
    if (pid < 0) {
        close(report[0]);
        errno = error;
        return -1;
    }
    // Making the child a group leader would race with its setsid().
    if (mode != LaunchMode::Detached) setpgid(pid, pid);
    ssize_t count;
    do { count = read(report[0], &error, sizeof(error)); } while (count < 0 && errno == EINTR);
    if (count < 0) error = EIO; // No reliable exec receipt; do not automatically retry.
    close(report[0]);
    if (count == 0) return pid;
    startup->complete();
    if (count > 0) {
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        if (count != sizeof(error)) error = EIO;
    }
    errno = error;
    return -1;
}

namespace XdgCli {
static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// Decode only URI operands. Percent signs, '?' and '#' in paths are literal.
static bool local_path(std::string_view arg, std::string &path) {
    constexpr std::string_view letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    auto colon = arg.find(':');
    if (colon == arg.npos || !colon || letters.find(arg.front()) == letters.npos ||
        arg.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-.") != colon) {
        path = arg;
        return true;
    }
    if (colon != 4 || strncasecmp(arg.data(), "file", 4)) return false;
    arg.remove_prefix(5);
    if (arg.substr(0, 2) == "//") {
        arg.remove_prefix(2);
        auto slash = arg.find('/');
        if (slash != 0 && (slash != 9 || strncasecmp(arg.data(), "localhost", 9))) return false;
        arg.remove_prefix(slash);
    }
    if (arg.empty() || arg.front() != '/' || arg.find_first_of("?#") != arg.npos) return false;
    for (size_t i = 0; i < arg.size(); ++i) {
        if (arg[i] != '%') {
            path += arg[i];
            continue;
        }
        if (i + 2 >= arg.size()) return false;
        int hi = hex_digit(arg[i + 1]), lo = hex_digit(arg[i + 2]);
        if (hi < 0 || lo < 0 || (!hi && !lo)) return false;
        path += static_cast<char>(hi * 16 + lo);
        i += 2;
    }
    return true;
}

int registry_error(const char *tool, const std::string &mime, int error) {
    if (error == ENOTRECOVERABLE || error == EINPROGRESS) {
        fprintf(stderr, "%s: %s (%s)\n", tool, error == EINPROGRESS ? "defaults published; synchronization pending" :
                "unresolved association journal; inspect mimeapps.list and .xdg-associations.journal", mime.c_str());
        return error == EINPROGRESS ? PublishedUnsynced : Conflict;
    }
    fprintf(stderr, "%s: XDG applications and preferences (%s): %s\n", tool, mime.c_str(),
            error == EAGAIN ? "changed during lookup; retry" : strerror(error));
    return error == EAGAIN ? Conflict : AssociationError;
}

// The registry returns eligible handlers in default-first order. Capture the
// version in that same scan so a later prompt cannot silently rebase a choice.
int resolve(const char *tool, const std::string &mime, std::vector<XdgApp> &apps, bool only_default,
            XdgRegistry::Version &version) {
    int error = 0;
    // Keep the concrete MIME key even when the first candidate is inherited.
    // Query, launch and the chooser use the same ranked snapshot.
    apps = XdgRegistry::scan_applications(mime, version, error);
    if (error) return registry_error(tool, mime, error);
    if (only_default && apps.size() > 1) apps.resize(1);
    if (apps.empty()) {
        fprintf(stderr, "%s: no usable application for %s\n", tool, mime.c_str());
        return AssociationError;
    }
    return 0;
}

const XdgApp *select_app(const char *tool, const std::string &mime, const std::vector<XdgApp> &apps,
                         const std::string &id) {
    for (const auto &app : apps) if (app.id == id) return &app;
    fprintf(stderr, "%s: %s is not available for %s\n", tool, id.c_str(), mime.c_str());
    return nullptr;
}

bool Document::fail(const char *reason) const {
    fprintf(stderr, "%s: %s: %s\n", tool, operand.c_str(), reason);
    return false;
}

bool Document::current() const {
    // Re-resolve the decoded operand too: a symlink may now point elsewhere.
    char absolute[PATH_MAX];
    file_version_t dir{}, file{};
    if (!realpath(operand.c_str(), absolute)) return fail(strerror(errno));
    if (path != absolute) return fail("document path changed");
    if (approved && access(path.c_str(), R_OK)) return fail(strerror(errno));
    if (szpont_lversion(path.c_str(), &file) < 0 || szpont_lversion(parent.c_str(), &dir) < 0)
        return fail(strerror(errno));
    // Unrelated sibling changes do not invalidate the parent identity.
    if (!DocumentLaunch::same_object(directory, dir)) return fail("parent directory changed");
    if (!DocumentLaunch::same_object(version, file) || version.changes != file.changes)
        return fail("document changed");
    return true;
}

// MIME detection also accepts UTF-16 and legacy Polish code pages. Nano
// requires a complete UTF-8 stream, not just the bounded recognition sample.
bool Document::require_utf8() const {
    auto reject = [&](int error) {
        fail(nano_error(error));
        errno = error;
        return false;
    };
    int fd;
    do fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
    while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        int error = errno;
        return reject(current() ? error : ECANCELED);
    }
    struct stat st{};
    file_version_t opened{}, after{};
    int error = 0;
    if (fstat(fd, &st) || fversion(fd, &opened)) error = errno;
    else if (!same_version(version, opened)) error = ECANCELED;
    else if (!S_ISREG(st.st_mode) || st.st_size < 0) error = EINVAL;
    unsigned char buf[probe_limit + 3];
    size_t pending = 0;
    off_t remaining = st.st_size;
    bool eof = false;
    while (!error && (!eof || pending)) {
        if (!eof && pending < sizeof(buf)) {
            ssize_t n = read(fd, buf + pending, sizeof(buf) - pending);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { error = errno; break; }
            if (n > remaining || (!n && remaining)) { error = EIO; break; }
            eof = !n;
            remaining -= n;
            pending += n;
            continue;
        }
        size_t consumed = 0;
        if (utf8_text(buf, pending, &consumed) != Utf8Probe::Text) { error = EILSEQ; break; }
        pending -= consumed;
        memmove(buf, buf + consumed, pending);
    }
    // A replacement or concurrent write takes precedence over a decoding
    // error from bytes that no longer describe the selected document.
    if (fversion(fd, &after)) error = errno;
    else if (!same_version(version, after)) error = ECANCELED;
    if (close(fd) && !error) error = errno;
    if (!current()) error = ECANCELED;
    return !error || reject(error);
}

bool Document::probe(std::string &type) const {
    type.clear();
    struct stat st{};
    if (lstat(path.c_str(), &st) < 0) return fail(strerror(errno));
    if (!current()) return false;
    if (approved && !S_ISREG(st.st_mode) && (folder || !S_ISDIR(st.st_mode)))
        return fail("expected a regular document or directory");
    if (folder || S_ISDIR(st.st_mode)) type = "inode/directory";
    else if (S_ISREG(st.st_mode)) {
        int error;
        type = XdgRegistry::document_type(path.substr(path.rfind('/') + 1), path, error);
        if (error) return fail(error == EAGAIN ? "document changed during MIME detection" : strerror(error));
    }
    return current();
}

bool Document::prepare(const char *arg, const DocumentLaunch::File *approval, bool containing_folder) {
    operand.clear();
    if (!local_path(arg, operand)) {
        fprintf(stderr, "%s: invalid or unsupported URI: %s\n", tool, arg);
        return false;
    }
    approved = approval != nullptr;
    folder = approved && containing_folder;
    if (approved) {
        const auto &file = *approval;
        path = file.path;
        parent = path.substr(0, path.rfind('/'));
        version = file.version;
        directory = file.parent;
        if (parent.empty() || path.size() >= 256 || path != operand) return fail("invalid search result");
    } else if (!snapshot_document(*this)) return fail(strerror(errno));
    if (!probe(mime)) return false;
    return !mime.empty() || fail("unsupported or unreadable document");
}

int report_update(const char *tool, const XdgRegistry::Result &result) {
    using Update = XdgRegistry::UpdateStatus;
    switch (result.status) {
    case Update::Conflict:
        fprintf(stderr, "%s: association conflict for %s; retry with current settings\n", tool, result.mime.c_str());
        return Conflict;
    case Update::PublishedUnsynced:
        fprintf(stderr, "%s: defaults published but synchronization failed: %s\n", tool, strerror(result.error));
        return PublishedUnsynced;
    case Update::Indeterminate:
        if (result.error == ENOTRECOVERABLE || result.error == EINPROGRESS)
            return registry_error(tool, result.mime.empty() ? "mimeapps.list" : result.mime, result.error);
        fprintf(stderr, "%s: cannot verify publication; check mimeapps.list before retrying: %s\n", tool, strerror(result.error));
        return AssociationError;
    case Update::Failed:
        fprintf(stderr, "%s: cannot update mimeapps.list: %s\n", tool, strerror(result.error));
        return AssociationError;
    case Update::Published:
    case Update::Unchanged:
        return 0;
    }
    return AssociationError;
}
} // namespace XdgCli

} // namespace SzpontDesktop
