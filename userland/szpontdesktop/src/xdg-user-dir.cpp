#include "xdg-utils.h"
extern "C" {
#include "xdg-user-dir-lookup.h"
}
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
int canonicalize(int argc, char **argv) {
    bool options = true;
    int status = 0;
    for (int i = 1; i < argc; ++i) {
        if (options && !strcmp(argv[i], "--")) { options = false; continue; }
        if (options && !strcmp(argv[i], XDG_BACKEND_OPTION)) { puts("libc"); continue; }
        if (options && argv[i][0] == '-') return XDG_SYNTAX;
        char *path = realpath(argv[i], nullptr);
        if (!path) { printf("xdg-realpath: %s: %s\n", argv[i], strerror(errno)); status = XDG_FILE_MISSING; continue; }
        int result = puts(path);
        free(path);
        if (result < 0) return XDG_OPERATION_FAILED;
    }
    return status;
}

using Settings = std::map<std::string, std::string>;
bool read_settings(const std::string &path, Settings &values) {
    struct stat st{};
    if (lstat(path.c_str(), &st)) return errno == ENOENT;
    if (!S_ISREG(st.st_mode) || st.st_size > 65536) return false;
    FILE *file = fopen(path.c_str(), "r");
    if (!file) return false;
    char line[512];
    bool valid = true;
    while (fgets(line, sizeof(line), file)) {
        if (!strchr(line, '\n') && !feof(file)) { valid = false; break; }
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq++ = 0;
        values[line] = eq;
    }
    valid = valid && !ferror(file);
    return !fclose(file) && valid;
}

bool ensure_directory(const std::string &path) {
    if (!mkdir(path.c_str(), 0700)) return true;
    struct stat st{};
    return errno == EEXIST && !lstat(path.c_str(), &st) && S_ISDIR(st.st_mode) &&
           st.st_uid == geteuid() && !(st.st_mode & 0022);
}

bool initialize(const std::string &home, const std::string &config) {
    const auto profile = config + "/user-dirs.dirs";
    struct stat st{};
    if (!lstat(profile.c_str(), &st)) return S_ISREG(st.st_mode);
    if (errno != ENOENT) return false;
    Settings defaults, options;
    const char *dirs = getenv("XDG_CONFIG_DIRS");
    std::string roots = dirs && *dirs ? dirs : "/etc/xdg";
    for (;;) {
        auto split = roots.rfind(':');
        auto dir = roots.substr(split == roots.npos ? 0 : split + 1);
        if (!dir.empty() && dir.front() == '/' &&
            (!read_settings(dir + "/user-dirs.conf", options) ||
             !read_settings(dir + "/user-dirs.defaults", defaults))) return false;
        if (split == roots.npos) break;
        roots.resize(split);
    }
    if (!read_settings(config + "/user-dirs.conf", options)) return false;
    if (!strcasecmp(options["enabled"].c_str(), "false") || options["enabled"] == "0") return true;
    if (defaults.empty() || !ensure_directory(config)) return false;
    std::string data;
    for (const auto &[key, value] : defaults) {
        if (key.empty() || key.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_") != key.npos ||
            value.empty() || value.front() == '/' || value.find_first_of("\"\\$`\t") != value.npos ||
            key.size() + value.size() > 480) return false;
        for (size_t start = 0; start < value.size();) {
            auto end = value.find('/', start);
            auto part = value.substr(start, end - start);
            if (part.empty() || part == "." || part == ".." || !ensure_directory(home + "/" + value.substr(0, end)))
                return false;
            if (end == value.npos) break;
            start = end + 1;
        }
        data += "XDG_" + key + "_DIR=\"$HOME/" + value + "\"\n";
    }
    // A concurrent Szponter or settings publication always wins.
    auto tmp = config + "/.user-dirs.XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return false;
    size_t offset = 0;
    while (offset < data.size()) {
        ssize_t n = write(fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        offset += n;
    }
    bool ok = offset == data.size() && !fsync(fd);
    if (close(fd)) ok = false;
    if (ok && !renameat2(tmp.c_str(), profile.c_str(), RENAME_NOREPLACE)) return true;
    bool exists = ok && errno == EEXIST;
    unlink(tmp.c_str());
    return exists;
}
} // namespace

int main(int argc, char **argv) {
    const char *slash = strrchr(argv[0], '/');
    const char *tool = slash ? slash + 1 : argv[0];
    bool paths = !strcmp(tool, "xdg-realpath"), update = !strcmp(tool, "xdg-user-dirs-update");
    if (paths && argc == 2 && !strcmp(argv[1], "--manual"))
        return puts(XDG_REALPATH_MANUAL) < 0 ? XDG_OPERATION_FAILED : 0;
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        printf("%s (SzpontOS, xdg-utils %s)\n", tool, XDG_VERSION);
        return 0;
    }
    bool help = argc == 2 && !strcmp(argv[1], "--help");
    if (help || (paths ? argc < 2 : argc != (update ? 1 : 2))) {
        fprintf(help ? stdout : stderr, "Usage: %s%s\n", tool,
                paths ? " [--get-backend] [--] PATH..." : update ? "" : " NAME");
        return help ? 0 : XDG_SYNTAX;
    }
    if (paths) return canonicalize(argc, argv);
    const char *home = getenv("HOME"), *base = getenv("XDG_CONFIG_HOME");
    if (!home || *home != '/') return XDG_OPERATION_FAILED;
    if (base && *base != '/') { unsetenv("XDG_CONFIG_HOME"); base = nullptr; }
    auto config = base ? std::string(base) : std::string(home) + "/.config";
    if (update) {
        if (initialize(home, config)) return 0;
        fprintf(stderr, "%s: cannot initialize %s/user-dirs.dirs\n", tool, config.c_str());
        return XDG_OPERATION_FAILED;
    }
    if (!*argv[1] || strspn(argv[1], "ABCDEFGHIJKLMNOPQRSTUVWXYZ_") != strlen(argv[1])) return XDG_SYNTAX;
    struct stat st{};
    auto profile = config + "/user-dirs.dirs";
    if (lstat(profile.c_str(), &st)) {
        // A console login may precede the first graphical autostart.
        if (errno != ENOENT || !initialize(home, config)) return XDG_OPERATION_FAILED;
    } else if (!S_ISREG(st.st_mode) || st.st_size > 65536) return XDG_OPERATION_FAILED;
    char *dir = xdg_user_dir_lookup(argv[1]);
    if (!dir) return XDG_OPERATION_FAILED;
    int result = puts(dir);
    free(dir);
    return result < 0 ? XDG_OPERATION_FAILED : 0;
}
