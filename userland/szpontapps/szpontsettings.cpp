/*
 * SzpontOS System & Experience Settings Center
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <SzpontUI/SzpontUI.hpp>
#include <SzpontSession/SettingsJournal.hpp>

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontTerminal/TerminalControls.hpp>
#include <SzpontTerminal/TerminalWidget.hpp>
#include <SzpontSession/session_settings.h>
#include "szpontsettings_locale.hpp"
#include "settings_catalog.hpp"
#include "settings_mime_trial.hpp"
#include "settings_preset_mime.hpp"
#include "settings_startup_repair.hpp"
// The backup codec embeds the same localized collection fragments as FilePicker.
#include "../lib/libszpontui/src/Widgets/FilePickerLocale.hpp"
#include "settings_backup_journal.hpp"
#include "settings_history_export.hpp"
#include "settings_draft_recovery.hpp"
#include "settings_import_draft.hpp"
#include "settings_backup_comparison.hpp"
#include "settings_shortcut_draft.hpp"
#include "settings_regional_undo.hpp"
#include "settings_pins_transfer.hpp"
#include "settings_folder_migration.hpp"
#include "Config.hpp"
#include "ClipboardPreferences.hpp"
#include "DisplayProfile.hpp"
#include "XdgApp.hpp"
#include "AutostartSchedule.hpp"
#include "MimeHistoryReview.hpp"
#include "WindowPlacementStore.hpp"
#include "Shortcuts.hpp"
#include <cerrno>
#include <X11/keysym.h>
#include <arpa/inet.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <X11/Xlib.h>
#undef None
#undef Status
#undef Always
#include "settings_effective_session.hpp"
#include "DisplayRecoveryStatus.hpp"

namespace Keys = SzpontDesktop::Shortcuts;
namespace Bindings = SettingsTransfer::Bindings;
namespace Sets = SettingsTransfer::Picker;
namespace Regions = SettingsTransfer::Regions;
namespace Named = SettingsTransfer::Named;
namespace DocPins = SettingsTransfer::DocumentPins;
namespace Calc = SettingsTransfer::Calc;
namespace Trial = SettingsMimeTrial;

using namespace SzpontUI;
using namespace SzpontTerminal;
using SzpontDesktop::XdgRegistry;
namespace MimeHistory = SzpontDesktop::MimeHistory;
namespace ClipboardPrefs = SzpontDesktop::ClipboardPreferences;
using SzpontDesktop::StartupPreference;
using SzpontDesktop::StartupRepair;
using SzpontDesktop::StartupSchedule;
using SzpontDesktop::TerminalChoice;
using SzpontSession::FileSnapshot;
using SzpontSession::SettingsJournal;
using SzpontSession::replace_text;

namespace {

// Changed only before starting a save worker or after its Done handoff.
bool polish_ui = false;

std::string tr(std::string_view key) {
    return std::string(SettingsLocale::translate(key, polish_ui));
}

std::string type_label(const std::string &mime) {
    if (mime == XdgRegistry::settings_mime) return tr("Settings backup");
    if (mime == "inode/directory") return tr("Folders");
    if (mime == "text/plain") return tr("Text");
    if (mime == "image/png") return "PNG";
    if (mime == "image/jpeg") return "JPEG";
    if (mime == "image/bmp") return "BMP";
    return mime;
}

bool uses_polish(const session_settings_t &region) {
    return !strcmp(region.lang, "LANG=pl_PL.UTF-8");
}

std::string trim(const std::string &text) {
    auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

std::string lower_str(std::string s) {
    for (char &c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

std::vector<std::string> split_csv(const std::string &s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',') {
            auto t = trim(cur);
            if (!t.empty()) out.push_back(t);
            cur.clear();
        } else {
            cur += c;
        }
    }
    auto t = trim(cur);
    if (!t.empty()) out.push_back(t);
    return out;
}

std::string join_csv(const std::vector<std::string> &items) {
    std::string out;
    for (const auto &item : items) {
        if (!out.empty()) out += ",";
        out += item;
    }
    return out;
}

bool read_file_lines(const std::string &path, std::vector<std::string> &lines) {
    FILE *f = fopen(path.c_str(), "r");
    if (!f) return false;
    lines.clear();
    char buf[512];
    while (fgets(buf, sizeof(buf), f)) lines.emplace_back(buf);
    bool ok = !ferror(f);
    return fclose(f) == 0 && ok;
}

std::string unquote(std::string s) {
    s = trim(s);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\'')))
        return s.substr(1, s.size() - 2);
    return s;
}

enum ConfigFile { HostFile, ResolverFile, ServicesFile, LoginFile, DirsFile, FileCount };
enum ConfigField { Host, Primary, Secondary, Network, Httpd, Sshd, Title, Username, AllowRoot,
                   DocumentsDir, DownloadDir, DesktopDir, PicturesDir, MusicDir, VideosDir, FieldCount };
constexpr const char *config_paths[] = {"/etc/hostname", "/etc/resolv.conf", "/etc/rc.conf", "/etc/szpontlogin.conf"};
constexpr const char *field_names[] = {"hostname", "Primary DNS", "Secondary DNS", "network_enable",
                                       "httpd_enable", "sshd_enable", "title", "default_user", "allow_root",
                                       "Documents", "Downloads", "Desktop", "Pictures", "Music", "Videos"};
constexpr int DirCount = FieldCount - DocumentsDir;
namespace FoldersTransfer = SettingsTransfer::Directories;
namespace ShellTransfer = SettingsTransfer::Shell;
namespace EditorTransfer = SettingsTransfer::Editor;
namespace ViewerTransfer = SettingsTransfer::Viewer;
namespace Places = SettingsTransfer::Bookmarks;
namespace Clips = SettingsTransfer::Snippets;
namespace Launcher = SettingsTransfer::Launcher;
namespace Searches = SettingsTransfer::AppSearch;
namespace Desks = SettingsTransfer::Workspaces;
namespace Rules = SzpontDesktop::WorkspaceRules;
using PlacementStore = SzpontDesktop::WindowPlacementStore;
using RuleSection = SettingsTransfer::Placement::Section;
static_assert(Rules::count == Desks::count);
constexpr auto &dir_names = FoldersTransfer::names;
static_assert(std::size(dir_names) == DirCount && std::size(field_names) == FieldCount);
std::string dir_key(int key) { return std::string("XDG_") + dir_names[key - DocumentsDir] + "_DIR"; }

std::string dir_value(std::string value) {
    if (value.rfind("${HOME}/", 0) == 0 || value == "${HOME}") value.replace(0, 7, "$HOME");
    if (value == "$HOME") return "$HOME/";
    if (!value.empty() && value.front() != '/' && value.front() != '$') value.insert(0, "$HOME/");
    return value;
}

using DirDefaults = std::array<std::string, DirCount>;
DirDefaults dir_defaults() {
    DirDefaults result;
    for (int i = 0; i < DirCount; ++i) result[i] = dir_value(field_names[DocumentsDir + i]);
    std::vector<std::string> lines;
    if (read_file_lines("/etc/xdg/user-dirs.defaults", lines)) {
        for (const auto &line : lines) {
            auto eq = line.find('=');
            if (eq == line.npos) continue;
            auto value = unquote(line.substr(eq + 1));
            for (size_t i = 0; i < result.size(); ++i)
                if (!value.empty() && trim(line.substr(0, eq)) == dir_names[i]) result[i] = dir_value(value);
        }
    }
    return result;
}

std::string expand_dir(std::string path) {
    const char *home = getenv("HOME");
    if (!home || *home != '/') return {};
    if (path.rfind("${HOME}/", 0) == 0) path.replace(0, 7, "$HOME");
    if (path.rfind("$HOME/", 0) == 0) path.replace(0, 5, !strcmp(home, "/") ? "" : home);
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path;
}
constexpr const char *fallbacks[] = {"szpontos", "", "", "true", "true", "true", "Welcome to SzpontOS", "szpont", "true"};
using FieldValue = std::optional<std::string>;
struct ConfigBase {
    bool readable{};
    file_version_t version{};
    std::array<FieldValue, FieldCount> values{};

    std::string displayed(int key) const {
        if (key >= DocumentsDir) return values[key].value_or("");
        // Unknown boolean spellings display as off, but keep their raw value
        // for conflict detection and never rewrite them on unrelated edits.
        if ((key >= Network && key <= Sshd) || key == AllowRoot)
            return !values[key] || *values[key] == "true" ? "true" : "false";
        return values[key].value_or(fallbacks[key]);
    }
};

// Offsets refer to the current file, never the copy used to populate the form.
// Only the effective assignment and the first two resolver slots are editable.
struct ConfigDocument : ConfigBase {
    struct Span { size_t begin{}, end{}, directive{}; };
    std::array<Span, FieldCount> spans{};
    size_t login_insert{};
    bool general_header{};

    ConfigDocument(int file, const std::string &text, file_version_t id, const DirDefaults &defaults = {}) {
        version = id;
        readable = text.find('\0') == std::string::npos;
        if (!readable) return;
        if (file == DirsFile) {
            for (int key = DocumentsDir; key < FieldCount; ++key) values[key] = defaults[key - DocumentsDir];
        }
        bool general = true;
        int resolver = Primary;
        login_insert = text.size();
        for (size_t pos = 0, next; pos < text.size(); pos = next) {
            size_t nl = text.find('\n', pos);
            next = nl == std::string::npos ? text.size() : nl + 1;
            auto line = text.substr(pos, nl - pos);
            if (file == DirsFile) {
                auto eq = line.find('=');
                if (eq == line.npos) continue;
                auto name = trim(line.substr(0, eq));
                for (int key = DocumentsDir; key < FieldCount; ++key) {
                    if (name != dir_key(key)) continue;
                    auto begin = line.find_first_not_of(" \t\r", eq + 1);
                    if (begin == line.npos) begin = eq + 1;
                    auto end = line.find_last_not_of(" \t\r") + 1;
                    if (line[begin] == '"' || line[begin] == '\'') {
                        auto quote = begin + 1;
                        for (; quote < end; ++quote) {
                            if (line[quote] == '\\') ++quote;
                            else if (line[quote] == line[begin]) break;
                        }
                        if (quote >= end) continue;
                        auto rest = line.find_first_not_of(" \t\r", quote + 1);
                        if (rest != line.npos && line[rest] != '#') continue;
                        end = quote + 1;
                    } else {
                        end = std::min(end, line.find('#', begin));
                        while (end > begin && (line[end - 1] == ' ' || line[end - 1] == '\t')) --end;
                    }
                    values[key] = dir_value(unquote(line.substr(begin, end - begin)));
                    spans[key] = {pos + begin, pos + end, pos + end};
                }
                continue;
            }
            auto comment = line.find_first_of(file == ServicesFile || file == HostFile ? "#" : "#;");
            // A literal punctuation mark in a greeter title is not a comment.
            while (file == LoginFile && comment != std::string::npos && comment &&
                   line[comment - 1] != ' ' && line[comment - 1] != '\t')
                comment = line.find_first_of("#;", comment + 1);
            if (comment != std::string::npos) line.resize(comment);
            auto start = line.find_first_not_of(" \t\r");
            if (start == std::string::npos) continue;
            size_t begin = start, end = line.find_last_not_of(" \t\r") + 1;
            int key = Host;
            if (file == ResolverFile) {
                auto space = line.find_first_of(" \t", start);
                if (line.substr(start, space - start) != "nameserver" || space >= end) continue;
                begin = line.find_first_not_of(" \t", space);
                end = std::min(end, line.find_first_of(" \t", begin));
                key = resolver++;
            } else if (file == ServicesFile || file == LoginFile) {
                if (file == LoginFile && line[start] == '[') {
                    if (general) login_insert = pos;
                    general = trim(line) == "[General]";
                    if (general) { general_header = true; login_insert = text.size(); }
                    continue;
                }
                auto eq = line.find('=');
                if (!general || eq == std::string::npos) continue;
                auto name = trim(line.substr(0, eq));
                int last = file == ServicesFile ? Sshd : AllowRoot;
                key = file == ServicesFile ? Network : Title;
                while (key <= last && name != field_names[key]) ++key;
                if (key > last) continue;
                begin = std::min(end, line.find_first_not_of(" \t", eq + 1));
            }
            auto value = line.substr(begin, end - begin);
            if ((key >= Network && key <= Sshd) || key == AllowRoot) {
                value = lower_str(unquote(value));
                if (value == "yes" || value == "1") value = "true";
                if (value == "no" || value == "0") value = "false";
            }
            values[key] = value;
            spans[key] = {pos + begin, pos + end, pos + start};
            if (key == Host || key == Secondary) break;
        }
    }

    std::string render(int file, const std::string &text, const std::map<int, std::string> &edits) const {
        std::string out = text, added;
        std::map<size_t, std::pair<size_t, std::string>> replacements;
        for (const auto &[key, draft] : edits) {
            auto value = file == ServicesFile ? std::string(draft == "true" ? "\"YES\"" : "\"NO\"") : draft;
            if (file == DirsFile) {
                value = "\"" + draft + "\"";
                auto span = spans[key];
                if (!span.end) { added += dir_key(key) + "=" + value + "\n"; continue; }
                // Both readers expect the closing quote at end of line.
                auto tail = trim(text.substr(span.end, text.find('\n', span.end) - span.end));
                if (!tail.empty()) value += "\n";
            }
            if (values[key]) {
                auto span = spans[key];
                auto begin = file == ResolverFile && value.empty() ? span.directive : span.begin;
                replacements[begin] = {span.end - begin, value};
            } else if (file == HostFile) added += value + "\n";
            else if (file == ResolverFile) added += "nameserver " + value + "\n";
            else added += std::string(field_names[key]) + (file == LoginFile ? " = " : "=") + value + "\n";
        }
        if (!added.empty()) {
            size_t at = file == LoginFile ? login_insert : out.size();
            if (file == LoginFile && !general_header && at != out.size()) added = "[General]\n" + added;
            if (at && out[at - 1] != '\n') added.insert(0, "\n");
            out.insert(at, added);
        }
        for (auto it = replacements.rbegin(); it != replacements.rend(); ++it)
            out.replace(it->first, it->second.first, it->second.second);
        return out;
    }
};

bool valid_config_field(int key, const std::string &value, bool check_directory = true) {
    if (std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; })) return false;
    if (key == Primary || key == Secondary) {
        struct in_addr address{};
        return value.empty() || (value.size() <= 15 && inet_pton(AF_INET, value.c_str(), &address) == 1);
    }
    if (value.empty()) return false;
    if (key >= DocumentsDir) {
        if (value == "$HOME/" || value == "${HOME}/") return true;
        auto path = expand_dir(value);
        if (path.size() <= 1 || path.front() != '/' || path.size() >= 256 ||
            path.find_first_of("$`\"\\") != path.npos || path.find("//") != path.npos ||
            path.find("/.") != path.npos || (path + '/').find("/Trash/") != path.npos) return false;
        if (!check_directory) return true;
        struct stat st{};
        return !stat(path.c_str(), &st) ? S_ISDIR(st.st_mode) : errno == ENOENT;
    }
    if (key == Title) return value.size() <= 192 && value.front() != '#' && value.front() != ';' &&
        value.find(" #") == std::string::npos && value.find(" ;") == std::string::npos;
    if (key == Username) return value.size() <= 32 && value.front() != '-' &&
        value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") == std::string::npos;
    if (key != Host) return value == "true" || value == "false";
    if (value.size() > 253 || value.back() == '.') return false;
    for (size_t pos = 0; pos < value.size();) {
        auto dot = value.find('.', pos);
        auto label = value.substr(pos, dot - pos);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
            label.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            return false;
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    return true;
}

std::string format_kb(size_t kb) {
    char buf[48];
    if (kb < 1024) snprintf(buf, sizeof(buf), "%zu KB", kb);
    else if (kb < 1024 * 1024) snprintf(buf, sizeof(buf), "%.1f MB", kb / 1024.0);
    else snprintf(buf, sizeof(buf), "%.2f GB", kb / (1024.0 * 1024.0));
    return buf;
}

std::string format_uptime(uint32_t sec) {
    uint32_t d = sec / 86400;
    uint32_t h = (sec % 86400) / 3600;
    uint32_t m = (sec % 3600) / 60;
    uint32_t s = sec % 60;
    char buf[64];
    if (d > 0) snprintf(buf, sizeof(buf), "%ud %02uh %02um %02us", d, h, m, s);
    else snprintf(buf, sizeof(buf), "%02uh %02um %02us", h, m, s);
    return buf;
}

pid_t spawn_detached(const char *program, const char *argument = nullptr) {
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        const char *argv[] = {program, argument, nullptr};
        execvp(program, const_cast<char *const *>(argv));
        _exit(127);
    }
    return pid;
}

struct NetIfInfo {
    std::string name;
    std::string ip;
    std::string netmask;
    bool up{false};
    bool loopback{false};
};

struct StorageRow {
    std::string label, detail, extra{};
};

struct StorageProbe {
    struct stat directory{};
    struct statvfs fs{};
    file_version_t version{};
    int error{}, write_error{};
    bool counters{}, browse{}, linked{};

    bool blocks_known() const {
        return counters && fs.f_blocks && fs.f_blocks != UINT64_MAX &&
               fs.f_bfree <= fs.f_blocks && fs.f_bavail <= fs.f_bfree;
    }
    bool inodes_known() const {
        return counters && fs.f_files && fs.f_files != UINT64_MAX &&
               fs.f_ffree <= fs.f_files && fs.f_favail <= fs.f_ffree;
    }
    bool readonly() const { return write_error == EROFS || (counters && (fs.f_flag & ST_RDONLY)); }

    bool matches(const StorageProbe &now, bool root = false) const {
        if (error || now.error) return error == now.error;
        return directory.st_dev == now.directory.st_dev && directory.st_ino == now.directory.st_ino &&
               directory.st_uid == now.directory.st_uid && directory.st_mode == now.directory.st_mode &&
               directory.st_gid == now.directory.st_gid && counters == now.counters &&
               (!counters || (fs.f_fsid == now.fs.f_fsid && fs.f_flag == now.fs.f_flag)) &&
               write_error == now.write_error && browse == now.browse && linked == now.linked &&
               (root && version.filesystem ? session_same_object(&version, &now.version)
                                           : session_same_version(&version, &now.version));
    }
};

StorageProbe probe_storage(const std::string &path) {
    StorageProbe p;
    if (path.empty() || path.front() != '/') { p.error = EINVAL; return p; }
    const char *name = path.c_str();
    int fd = open(name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        if (fstat(fd, &p.directory)) p.error = errno;
        else {
            if (fversion(fd, &p.version)) p.version = {};
            p.counters = !fstatvfs(fd, &p.fs);
        }
        close(fd);
    } else {
        // Write + search can be granted without permission to list names.
        if (stat(name, &p.directory)) p.error = errno;
        else if (!S_ISDIR(p.directory.st_mode)) p.error = ENOTDIR;
        else {
            struct stat entry{};
            if (!lstat(name, &entry) && S_ISDIR(entry.st_mode) && szpont_lversion(name, &p.version)) p.version = {};
            p.counters = !statvfs(name, &p.fs);
        }
    }
    if (!p.error) {
        struct stat entry{};
        p.linked = lstat(name, &entry) || !S_ISDIR(entry.st_mode);
        if (faccessat(AT_FDCWD, name, W_OK | X_OK, AT_EACCESS)) p.write_error = errno;
        p.browse = !faccessat(AT_FDCWD, name, R_OK | X_OK, AT_EACCESS);
    }
    return p;
}

struct Volume {
    std::string source, path, type, options;
    StorageProbe probe{};
};

bool read_mounts(std::vector<Volume> &mounts) {
    FILE *file = fopen("/proc/mounts", "r");
    if (!file) return false;
    char *line = nullptr;
    size_t capacity = 0;
    bool valid = true;
    ssize_t length;
    while ((length = getline(&line, &capacity, file)) >= 0) {
        if (!length || line[length - 1] != '\n' || memchr(line, 0, length)) { valid = false; break; }
        // As in df, procfs leaves spaces in mount paths unescaped.
        char *path = strchr(line, ' ');
        if (!path || path == line || path[1] != '/') { valid = false; break; }
        *path++ = 0;
        char *field = nullptr, *options = nullptr;
        for (int i = 0; i < 4; ++i) {
            field = strrchr(path, ' ');
            if (!field || !field[1]) { valid = false; break; }
            *field++ = 0;
            if (i == 2) options = field;
        }
        if (!valid) break;
        size_t n = strlen(path);
        while (n > 1 && path[n - 1] == '/') path[--n] = 0;
        mounts.push_back({line, path, field, options});
    }
    free(line);
    valid = valid && feof(file) && !ferror(file) && !mounts.empty();
    return fclose(file) == 0 && valid;
}

std::string storage_size(uint64_t blocks, uint64_t unit) {
    // Match df -h rounding, scaling the full product before narrowing.
    __uint128_t bytes = static_cast<__uint128_t>(blocks) * unit;
    const char *suffix = "BKMGTPEZY";
    unsigned fraction = 0;
    while (bytes >= 1024 && suffix[1]) {
        fraction = (static_cast<unsigned>(bytes & 1023) * 10 + 512) >> 10;
        bytes >>= 10;
        ++suffix;
    }
    if (fraction == 10) { ++bytes; fraction = 0; }
    auto value = std::to_string(static_cast<uint64_t>(bytes));
    if (fraction) value += "." + std::to_string(fraction);
    return value + " " + *suffix + (*suffix == 'B' ? "" : "iB");
}

StorageRow measure_volume(const Volume &volume) {
    StorageRow row{volume.path + "  (" + volume.source + ", " + volume.type + ")", {}};
    const auto &probe = volume.probe;
    const auto &s = probe.fs;
    if (probe.readonly() || volume.options == "ro") row.label += " · " + tr("Read-only");
    if (!probe.counters) {
        row.detail = tr("Cannot read volume");
        return row;
    }
    row.extra = tr("Free inodes: ") + (probe.inodes_known() ? std::to_string(s.f_favail) : tr("No data"));
    uint64_t unit = s.f_frsize ? s.f_frsize : s.f_bsize;
    if (!unit || unit == UINT64_MAX || !s.f_blocks || s.f_blocks == UINT64_MAX) {
        row.detail = tr("Space counters unavailable");
        return row;
    }
    row.detail = tr("Capacity: ") + storage_size(s.f_blocks, unit);
    std::string used = "—", reserved = "—", available = "—";
    if (s.f_bfree <= s.f_blocks) {
        uint64_t taken = s.f_blocks - s.f_bfree;
        used = storage_size(taken, unit);
        if (s.f_bavail <= s.f_bfree) {
            reserved = storage_size(s.f_bfree - s.f_bavail, unit);
            available = storage_size(s.f_bavail, unit);
            uint64_t usable = taken + s.f_bavail;
            if (usable) {
                unsigned pct = 0;
                while ((__uint128_t)pct * usable < (__uint128_t)taken * 100) ++pct;
                used += " (" + std::to_string(pct) + "%)";
            }
        }
    }
    row.detail += "   ·   " + tr("Used: ") + used;
    row.extra += "   ·   " + tr("Available: ") + available + "   ·   " + tr("Reserved: ") + reserved;
    return row;
}

ConfigBase storage_folders(const std::string &dirs, const std::string &selector, std::string &config) {
    // Read committed settings independently of the editable form and its merge baseline.
    const char *home = getenv("HOME");
    FileSnapshot account, file;
    if (!home || *home != '/' || dirs.empty() || !account.capture(selector, 220)) return {};
    std::string root = dirs.substr(0, dirs.rfind('/'));
    if (account.base.filesystem) {
        if (account.original.st_uid != geteuid() || (account.original.st_mode & 0022) ||
            account.data.find('\0') != std::string::npos ||
            !settings_config_root(home, account.data.c_str(), SETTINGS_EXISTING)) return {};
        root = account.data;
    } else if (!settings_config_root(home, root.c_str(), SETTINGS_OPTIONAL)) return {};
    config = root;
    if (!file.capture(root + "/user-dirs.dirs", 65536) || !account.matches(account.base) ||
        (file.base.filesystem && (file.original.st_uid != geteuid() || (file.original.st_mode & 0022)))) return {};
    return ConfigDocument(DirsFile, file.data, file.base, dir_defaults());
}

struct SaveLocation {
    std::string label, path, mount, open_path;
    StorageProbe probe{}, target{};
    int folder{-1};
    bool unsafe{}, disabled{}, mount_ro{}, supported{};

    bool restricted() const {
        return (probe.directory.st_mode & S_ISVTX) && geteuid() && geteuid() != probe.directory.st_uid;
    }

    bool problem() const {
        return !disabled && (probe.error || mount_ro || probe.readonly() || probe.write_error ||
               (probe.blocks_known() && !probe.fs.f_bavail) || (probe.inodes_known() && !probe.fs.f_favail) ||
               unsafe || probe.linked || !probe.browse || restricted() || !supported);
    }

    std::string status() const {
        if (disabled) return tr("Location disabled");
        if (path.empty() && label == "User Folders") return tr("Cannot read folder settings");
        if (probe.error) return tr(probe.error == EACCES || probe.error == EPERM ? "Permission denied" :
            probe.error == ENOENT || probe.error == ENOTDIR || probe.error == ELOOP ? "Location unavailable" : "No data");
        std::string issues;
        auto add = [&](const char *key) {
            if (!issues.empty()) issues += " · ";
            issues += tr(key);
        };
        if (mount_ro || probe.readonly()) add("Read-only");
        if (probe.blocks_known() && !probe.fs.f_bavail) add("No space for user");
        if (probe.inodes_known() && !probe.fs.f_favail) add("No free inodes");
        if (probe.write_error == EACCES || probe.write_error == EPERM) add("Permission denied");
        else if (probe.write_error && probe.write_error != EROFS) add("Access unknown");
        if (unsafe) add("Unsafe profile permissions");
        if (probe.linked) add("Linked folder");
        if (!probe.browse) add("Cannot list folder");
        if (restricted()) add("Replacement restricted");
        if (mount.empty()) add("No matching mount");
        else if (!supported) add("Document writes unsupported");
        if (!probe.version.filesystem) add("Version unknown");
        if (issues.empty() && (!probe.blocks_known() || !probe.inodes_known())) add("Incomplete counters");
        return issues.empty() ? tr("No detected obstacles") : issues;
    }
};

struct SystemSnapshot {
    std::string os_name{"SzpontOS"};
    std::string os_version{"1.0"};
    std::string build_id;
    std::string kernel{"SzpontOS x86_64"};
    std::string cpu_model{"x86_64 Processor"};
    int cpu_cores{1};
    size_t mem_total_kb{0};
    size_t mem_free_kb{0};
    size_t mem_used_kb{0};
    uint32_t uptime_sec{0};
    std::string gpu_driver{"Framebuffer / Modesetting"};
    bool httpd_running{false};
    bool sshd_running{false};
    std::vector<NetIfInfo> interfaces;
    std::vector<Volume> storage;
    std::vector<SaveLocation> locations;
    const char *storage_error{};
};

bool storage_rows(SystemSnapshot &snap, const std::string &dirs, const std::string &selector) {
    auto &mounts = snap.storage;
    if (!read_mounts(mounts)) {
        mounts.clear();
        snap.storage_error = "Cannot read mount table";
    }
    for (auto &volume : mounts) volume.probe = probe_storage(volume.path);
    const auto home = expand_dir("$HOME/");
    std::string config;
    auto folders = storage_folders(dirs, selector, config);
    enum Policy { Ordinary, Profile, Drafts, Private, Calculator };
    auto location = [&](std::string label, std::string path, Policy policy = Ordinary, int index = -1) {
        auto &row = snap.locations.emplace_back();
        row.label = std::move(label);
        row.folder = index;
        if (path == "$HOME/") { row.disabled = true; return; }
        row.path = path;
        auto &p = row.probe;
        p = probe_storage(path);
        if (!p.error) {
            // Match the resolved directory, including paths crossing a symlink or nested mount.
            for (const auto &v : mounts) {
                if (v.probe.error || v.probe.directory.st_dev != p.directory.st_dev) continue;
                if (p.counters && v.probe.counters && p.fs.f_fsid != v.probe.fs.f_fsid) continue;
                if (p.version.filesystem && v.probe.version.filesystem &&
                    p.version.filesystem != v.probe.version.filesystem) continue;
                row.mount = v.path + " (" + v.type + ")";
                row.mount_ro = v.options == "ro";
                row.supported = v.type == "ramfs" || v.type == "tmpfs" || v.type == "ext2";
                break;
            }
            if (policy != Ordinary) {
                row.unsafe = p.linked ||
                    p.directory.st_uid != geteuid() || (p.directory.st_mode & (policy == Profile ? 0022 : 0077)) ||
                    (policy == Calculator && (p.directory.st_mode & 07777) != 0700) ||
                    ((policy == Profile || policy == Drafts) &&
                     !settings_config_root(home.c_str(), path.c_str(), SETTINGS_EXISTING));
            }
        }
        // A missing directory can still be inspected from its nearest accessible parent.
        row.target = p;
        while (!path.empty() && path.front() == '/') {
            if (row.target.browse && row.target.version.filesystem) { row.open_path = path; break; }
            if (path == "/") break;
            path.resize(std::max<size_t>(1, path.rfind('/')));
            row.target = probe_storage(path);
        }
    };
    location("Home folder", home);
    if (!folders.readable) location("User Folders", {});
    else for (int key = DocumentsDir; key < FieldCount; ++key) {
        auto value = folders.displayed(key);
        location(field_names[key], value == "$HOME/" ? value : valid_config_field(key, value, false) ? expand_dir(value) : "",
                 Ordinary, key - DocumentsDir);
    }
    location("Account configuration", config, Profile);
    if (!config.empty()) location("Application settings", config + "/szpontos", Profile);
    auto session = expand_dir("$HOME/.config/szpontos");
    if (config.empty() || session != config + "/szpontos") location("Session configuration", session, Profile);
    location("Settings drafts", expand_dir("$HOME/.config/szpontos/drafts"), Drafts);
    location("SzpontEdit history", expand_dir("$HOME/.szpontedit"), Private);
    location("SzpontEdit recovery", expand_dir("$HOME/.szpontedit-recovery"), Private);
    location("SzpontCalc recovery", expand_dir("$HOME/.szpontcalc-recovery"), Calculator);

    std::string latest;
    auto check = storage_folders(dirs, selector, latest);
    if (config != latest || folders.readable != check.readable || folders.values != check.values ||
        !session_same_version(&folders.version, &check.version)) return false;
    for (const auto &row : snap.locations) {
        if (!row.disabled && !row.probe.matches(probe_storage(row.path))) return false;
        if (!row.open_path.empty() && row.open_path != row.path && !row.target.matches(probe_storage(row.open_path))) return false;
    }
    for (const auto &volume : mounts)
        if (!volume.probe.matches(probe_storage(volume.path), true)) return false;
    std::vector<Volume> current;
    if (!read_mounts(current)) return mounts.empty();
    return std::equal(mounts.begin(), mounts.end(), current.begin(), current.end(), [](const Volume &a, const Volume &b) {
        return a.path == b.path && a.source == b.source && a.type == b.type && a.options == b.options;
    });
}

SystemSnapshot collect_snapshot() {
    SystemSnapshot snap;

    struct utsname uts {};
    if (uname(&uts) == 0) {
        snap.kernel = std::string(uts.sysname) + " " + uts.release + " (" + uts.machine + ")";
    }

    std::vector<std::string> lines;
    if (read_file_lines("/etc/os-release", lines)) {
        for (const auto &line : lines) {
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            auto k = trim(line.substr(0, eq));
            auto v = unquote(line.substr(eq + 1));
            if (k == "PRETTY_NAME" && !v.empty()) snap.os_name = v;
            else if (k == "VERSION_ID" && !v.empty()) snap.os_version = v;
            else if (k == "BUILD_ID" && !v.empty()) snap.build_id = v;
        }
    }

    if (read_file_lines("/proc/cpuinfo", lines)) {
        int cores = 0;
        for (const auto &line : lines) {
            if (line.rfind("processor", 0) == 0) ++cores;
            else if (line.rfind("model name", 0) == 0) {
                auto colon = line.find(':');
                if (colon != std::string::npos) snap.cpu_model = trim(line.substr(colon + 1));
            }
        }
        if (cores > 0) snap.cpu_cores = cores;
    }

    if (read_file_lines("/proc/meminfo", lines)) {
        for (const auto &line : lines) {
            if (line.rfind("MemTotal:", 9) == 0) snap.mem_total_kb = strtoul(line.c_str() + 9, nullptr, 10);
            else if (line.rfind("MemFree:", 8) == 0) snap.mem_free_kb = strtoul(line.c_str() + 8, nullptr, 10);
        }
        snap.mem_used_kb = snap.mem_total_kb > snap.mem_free_kb ? (snap.mem_total_kb - snap.mem_free_kb) : 0;
    }

    if (FILE *f = fopen("/proc/uptime", "r")) {
        double up = 0.0;
        if (fscanf(f, "%lf", &up) == 1 && up >= 0.0) snap.uptime_sec = static_cast<uint32_t>(up);
        fclose(f);
    }

    // DRM GPU driver probe
    int drm_fd = open("/dev/dri/card0", O_RDONLY | O_CLOEXEC);
    if (drm_fd >= 0) {
        struct {
            int version_major, version_minor, version_patchlevel;
            size_t name_len;
            char *name;
            size_t date_len;
            char *date;
            size_t desc_len;
            char *desc;
        } ver{};
        char name_buf[64]{};
        ver.name = name_buf;
        ver.name_len = sizeof(name_buf) - 1;
        if (ioctl(drm_fd, 0xc0406400, &ver) == 0 && name_buf[0]) {
            snap.gpu_driver = std::string(name_buf) + " (DRM/KMS)";
        }
        close(drm_fd);
    }

    // Running daemons via /proc
    if (DIR *dir = opendir("/proc")) {
        while (auto *ent = readdir(dir)) {
            if (!isdigit(static_cast<unsigned char>(ent->d_name[0]))) continue;
            std::string p = std::string("/proc/") + ent->d_name + "/status";
            if (FILE *f = fopen(p.c_str(), "r")) {
                char line[256];
                while (fgets(line, sizeof(line), f)) {
                    if (strncmp(line, "Name:\t", 6) == 0) {
                        auto name = trim(line + 6);
                        if (name == "httpd") snap.httpd_running = true;
                        else if (name == "sshd") snap.sshd_running = true;
                        break;
                    }
                }
                fclose(f);
            }
        }
        closedir(dir);
    }

    // Network interfaces
    struct ifaddrs *ifap = nullptr;
    if (getifaddrs(&ifap) == 0 && ifap) {
        for (struct ifaddrs *cur = ifap; cur != nullptr; cur = cur->ifa_next) {
            if (!cur->ifa_name) continue;
            NetIfInfo info;
            info.name = cur->ifa_name;
            info.up = (cur->ifa_flags & IFF_UP) != 0;
            info.loopback = (cur->ifa_flags & IFF_LOOPBACK) != 0;
            info.ip = "-";
            info.netmask = "-";
            if (cur->ifa_addr && cur->ifa_addr->sa_family == AF_INET) {
                char buf[INET_ADDRSTRLEN]{};
                auto *sin = reinterpret_cast<struct sockaddr_in *>(cur->ifa_addr);
                if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) info.ip = buf;
            }
            if (cur->ifa_netmask && cur->ifa_netmask->sa_family == AF_INET) {
                char buf[INET_ADDRSTRLEN]{};
                auto *snm = reinterpret_cast<struct sockaddr_in *>(cur->ifa_netmask);
                if (inet_ntop(AF_INET, &snm->sin_addr, buf, sizeof(buf))) info.netmask = buf;
            }
            snap.interfaces.push_back(std::move(info));
        }
        freeifaddrs(ifap);
    }

    return snap;
}

struct StorageRequest {
    uint64_t id{};
    std::string dirs, selector;
    struct Result { uint64_t id{}; SystemSnapshot snapshot; };
    Result run() const {
        auto snap = collect_snapshot();
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (storage_rows(snap, dirs, selector)) return {id, std::move(snap)};
            snap.storage.clear();
            snap.locations.clear();
            snap.storage_error = nullptr;
        }
        snap.storage_error = "Mounts changed. Refreshing…";
        return {id, std::move(snap)};
    }
};

class SectionCard final : public Widget {
public:
    SectionCard(std::string title, std::string subtitle = {})
        : Widget("SectionCard"), title_(std::move(title)), subtitle_(std::move(subtitle)) {}

    struct Row {
        std::string label;
        std::string detail;
        std::shared_ptr<Widget> control;
        int custom_height{0};
        std::function<std::pair<std::string, std::string>()> render{};
        std::string extra{};
    };

    void add_row(std::string label, std::string detail, std::shared_ptr<Widget> control, int custom_height = 0) {
        if (control) add_child(control);
        rows_.push_back({std::move(label), std::move(detail), std::move(control), custom_height});
    }

    void add_full_widget(std::shared_ptr<Widget> widget, int height) {
        if (widget) add_child(widget);
        rows_.push_back({{}, {}, std::move(widget), height});
    }

    void replace_storage(const std::vector<StorageRow> &storage) {
        rows_.resize(rows_.size() - storage_count_);
        for (const auto &row : storage) {
            add_row(row.label, row.detail, nullptr, row.extra.empty() ? 44 : 64);
            rows_.back().extra = row.extra;
        }
        storage_count_ = storage.size();
        update();
    }

    void set_detail(const Widget *control, std::string detail, std::string extra = {}) {
        for (auto &row : rows_) {
            if (row.control.get() != control) continue;
            row.detail = std::move(detail);
            row.extra = std::move(extra);
            update();
            return;
        }
    }

    void add_dynamic_row(std::function<std::pair<std::string, std::string>()> render,
                         std::shared_ptr<Widget> control = nullptr) {
        auto [label, detail] = render();
        add_row(std::move(label), std::move(detail), std::move(control));
        rows_.back().render = std::move(render);
    }

    void set_status_badge(int row_idx, std::string badge, bool ok) {
        if (row_idx >= 0 && static_cast<size_t>(row_idx) < rows_.size()) {
            badges_[row_idx] = {std::move(badge), ok};
            update();
        }
    }

    int compute_height(int card_width) const {
        (void)card_width;
        const int pad = ui_px(16);
        const int header_h = subtitle_.empty() ? ui_px(30) : ui_px(46);
        int y = pad + header_h;
        const int gap = ui_px(10);
        for (size_t i = 0; i < rows_.size(); ++i) {
            if (i > 0) y += gap;
            const auto &r = rows_[i];
            int rh = r.custom_height > 0 ? ui_px(r.custom_height)
                                         : (r.detail.empty() ? ThemeManager::instance().control_height()
                                                             : ui_px(44));
            y += rh;
        }
        return y + pad;
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        const int pad = ui_px(16);
        const int header_h = subtitle_.empty() ? ui_px(30) : ui_px(46);
        const int gap = ui_px(10);
        int y = pad + header_h;
        row_rects_.clear();
        for (size_t i = 0; i < rows_.size(); ++i) {
            if (i > 0) y += gap;
            const auto &r = rows_[i];
            int rh = r.custom_height > 0 ? ui_px(r.custom_height)
                                         : (r.detail.empty() ? ThemeManager::instance().control_height()
                                                             : ui_px(44));
            Rect row_rect{pad, y, std::max(1, width() - 2 * pad), rh};
            row_rects_.push_back(row_rect);
            if (r.control) {
                if (r.label.empty()) {
                    r.control->arrange(row_rect);
                } else {
                    int ctrl_w = std::clamp(row_rect.width * 50 / 100, ui_px(150), ui_px(340));
                    if (dynamic_cast<Switch *>(r.control.get())) ctrl_w = ui_px(56);
                    int ctrl_h = std::min(rh, ThemeManager::instance().control_height());
                    int ctrl_y = row_rect.y + (rh - ctrl_h) / 2;
                    r.control->arrange({row_rect.right() - ctrl_w, ctrl_y, ctrl_w, ctrl_h});
                }
            }
            y += rh;
        }
    }

protected:
    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        Rect frame{0, 0, width(), height()};
        painter.fill_rounded_rect(frame, theme.corner_radius_card(), theme.surface());
        painter.draw_rounded_rect(frame, theme.corner_radius_card(), theme.surface_border(), 1);

        int pad = ui_px(16);
        painter.draw_text({pad, pad, width() - 2 * pad, ui_px(22)}, tr(title_),
                          theme.default_font().with_weight(FontWeight::Bold), theme.text_primary());
        if (!subtitle_.empty()) {
            painter.draw_text({pad, pad + ui_px(22), width() - 2 * pad, ui_px(18)}, tr(subtitle_),
                              theme.caption_font(), theme.text_secondary());
        }

        int sep_y = pad + (subtitle_.empty() ? ui_px(26) : ui_px(42));
        painter.fill_rect({pad, sep_y, std::max(0, width() - 2 * pad), 1}, theme.surface_border().with_opacity(0.6f));

        for (size_t i = 0; i < rows_.size() && i < row_rects_.size(); ++i) {
            const auto &r = rows_[i];
            const Rect &rr = row_rects_[i];
            if (r.label.empty()) continue;

            int text_w = r.control ? std::max(40, r.control->pos().x - rr.x - ui_px(12)) : rr.width;
            auto [label, detail] = r.render ? r.render() : std::make_pair(tr(r.label), tr(r.detail));
            if (detail.empty()) {
                painter.draw_text({rr.x, rr.y, text_w, rr.height}, label,
                                  theme.default_font(), theme.text_primary(),
                                  TextAlignment::Left, VerticalAlignment::Center);
            } else {
                painter.draw_text({rr.x, rr.y + ui_px(2), text_w, ui_px(20)}, label,
                                  theme.default_font(), theme.text_primary());
                painter.draw_text({rr.x, rr.y + ui_px(22), text_w, ui_px(18)}, detail,
                                  theme.caption_font(), theme.text_secondary());
                if (!r.extra.empty())
                    painter.draw_text({rr.x, rr.y + ui_px(42), text_w, ui_px(18)}, r.extra,
                                      theme.caption_font(), theme.text_secondary());
            }

            auto badge_it = badges_.find(static_cast<int>(i));
            if (badge_it != badges_.end() && !r.control) {
                const auto &b = badge_it->second;
                int bw = std::max(ui_px(76), painter.measure_text(b.first, theme.caption_font()).width + ui_px(18));
                int bh = ui_px(24);
                Rect br{rr.right() - bw, rr.y + (rr.height - bh) / 2, bw, bh};
                Color col = b.second ? theme.success() : theme.text_muted();
                painter.fill_rounded_rect(br, bh / 2, col.with_opacity(0.18f));
                painter.draw_rounded_rect(br, bh / 2, col.with_opacity(0.65f), 1);
                painter.draw_text(br, tr(b.first), theme.caption_font(), col, TextAlignment::Center, VerticalAlignment::Center);
            }
        }
    }

private:
    std::string title_;
    std::string subtitle_;
    std::vector<Row> rows_;
    size_t storage_count_{};
    std::vector<Rect> row_rects_;
    std::map<int, std::pair<std::string, bool>> badges_;
};

class TabPage : public Widget {
public:
    explicit TabPage(std::string name) : Widget(std::move(name)) {}

    void add_card(std::shared_ptr<SectionCard> card) {
        add_child(card);
        cards_.push_back(std::move(card));
    }

    int layout_cards(int avail_width) {
        const int pad = ui_px(16);
        const int gap = ui_px(14);
        int y = pad;
        int w = std::max(ui_px(220), avail_width - 2 * pad);
        for (auto &card : cards_) {
            if (!card->is_visible()) continue;
            int ch = card->compute_height(w);
            card->arrange({pad, y, w, ch});
            y += ch + gap;
        }
        return y;
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        layout_cards(bounds.width);
    }

protected:
    std::vector<std::shared_ptr<SectionCard>> cards_;
};

class ThemeSwatchesWidget final : public Widget {
public:
    ThemeSwatchesWidget() : Widget("ThemeSwatches") {}

protected:
    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        const std::array<std::pair<const char *, Color>, 5> swatches = {{
            {"BG", theme.background()},
            {"Surface", theme.surface()},
            {"Active", theme.surface_active()},
            {"Accent", theme.accent()},
            {"Success", theme.success()}
        }};
        const int gap = ui_px(8);
        const int n = static_cast<int>(swatches.size());
        const int item_w = std::max(ui_px(32), (width() - gap * (n - 1)) / n);
        for (int i = 0; i < n; ++i) {
            Rect r{i * (item_w + gap), 0, item_w, height()};
            painter.fill_rounded_rect(r, theme.corner_radius_button(), swatches[i].second);
            painter.draw_rounded_rect(r, theme.corner_radius_button(), theme.control_border(), 1);
            Color lum = (swatches[i].second.r * 299 + swatches[i].second.g * 587 + swatches[i].second.b * 114) > 128000
                            ? Color::from_hex("#0A1114")
                            : Color::from_hex("#ECF7F5");
            painter.draw_text(r, tr(swatches[i].first), theme.caption_font(), lum,
                              TextAlignment::Center, VerticalAlignment::Center);
        }
    }
};

// Keep the selection's identity across resizes, including while another image
// is being decoded. A replacement must be explicitly selected again.
std::string wallpaper_directory() {
    const char *home = getenv("HOME");
    if (!home || *home != '/') return {};
    return std::string(!strcmp(home, "/") ? "" : home) + "/.local/share/szpontos/wallpapers";
}

struct WallpaperSource {
    std::string path;
    struct stat selected{};
    file_version_t version{};
    std::string destination;
    SettingsTransfer::Wallpaper::Snapshot embedded;
    // Filesystems without version tokens need an exact byte comparison.
    std::shared_ptr<const std::string> unversioned;

    bool read_bytes(int fd, std::string &bytes, const std::atomic<bool> *cancel = nullptr) const {
        if (selected.st_size <= 0 || uint64_t(selected.st_size) > SettingsTransfer::Wallpaper::max_bytes) return false;
        bytes.resize(selected.st_size);
        for (size_t pos = 0; pos < bytes.size();) {
            if (cancel && *cancel) return false;
            ssize_t n = read(fd, bytes.data() + pos, std::min<size_t>(65536, bytes.size() - pos));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return !unversioned || bytes == *unversioned;
    }

    bool inspect() {
        int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return false;
        bool ok = !fstat(fd, &selected) && S_ISREG(selected.st_mode) && selected.st_size > 0 &&
                  uint64_t(selected.st_size) <= SettingsTransfer::Wallpaper::max_bytes;
        unsigned char signature{};
        if (ok) ok = pread(fd, &signature, 1, 0) == 1;
        if (ok && fversion(fd, &version)) {
            bool unsupported = errno == EOPNOTSUPP || errno == ENOSYS;
            auto bytes = std::make_shared<std::string>();
            ok = unsupported && read_bytes(fd, *bytes);
            unversioned = std::move(bytes);
        }
        close(fd);
        if (ok) choose_destination(signature);
        return ok;
    }

    // Keep this name stable across resizes and exact-pair merge retries.
    void choose_destination(unsigned char signature) {
        unsigned long nonce[2];
        if (getrandom(nonce, sizeof(nonce), 0) == sizeof(nonce)) {
            char name[64];
            snprintf(name, sizeof(name), "/import-%016lx%016lx", nonce[0], nonce[1]);
            auto dir = wallpaper_directory();
            if (!dir.empty()) destination = dir + name + (signature == 0x89 ? ".png" : ".jpg");
        }
    }

    bool matches(int fd) const {
        struct stat now{};
        file_version_t token{};
        return (unversioned || (!fversion(fd, &token) && session_same_version(&version, &token))) &&
               !fstat(fd, &now) && S_ISREG(now.st_mode) && now.st_dev == selected.st_dev && now.st_ino == selected.st_ino &&
               now.st_size == selected.st_size && now.st_mtime == selected.st_mtime &&
               now.st_mtim.tv_nsec == selected.st_mtim.tv_nsec && now.st_ctime == selected.st_ctime &&
               now.st_ctim.tv_nsec == selected.st_ctim.tv_nsec;
    }

    bool matches(std::string *copy = nullptr, const std::atomic<bool> *cancel = nullptr) const {
        if (embedded) {
            if (cancel && *cancel) return false;
            if (copy) *copy = embedded->bytes;
            return true;
        }
        int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return false;
        std::string check;
        bool ok = matches(fd);
        if (ok && (copy || unversioned)) ok = read_bytes(fd, copy ? *copy : check, cancel) && matches(fd);
        close(fd);
        return ok;
    }
};

struct WallpaperRequest {
    uint64_t id{};
    WallpaperSource source;
    Size size;
    struct Result {
        uint64_t id{};
        std::unique_ptr<BitmapSurface> image;
        WallpaperSource source;
    };

    Result run() {
        Result result{id, nullptr, {}};
        if (S_ISREG(source.selected.st_mode) ? source.matches() : source.inspect()) {
            result.image = load_artwork(source.path, size, true);
            if (!source.matches()) result.image.reset();
            else result.source = std::move(source);
        }
        return result;
    }
};

// One replaceable request and one result per worker. Only the UI thread
// touches Application, theme state and widgets.
template<class Request> class LatestWorker {
public:
    using Result = typename Request::Result;
    LatestWorker() {
        if (fd_ >= 0 && pthread_create(&thread_, nullptr, [](void *arg) -> void * {
                static_cast<LatestWorker *>(arg)->run();
                return nullptr;
            }, this)) {
            close(fd_);
            fd_ = -1;
        }
    }

    ~LatestWorker() {
        if (fd_ >= 0) {
            stop();
            pthread_join(thread_, nullptr);
            close(fd_);
        }
        pthread_cond_destroy(&wake_);
        pthread_mutex_destroy(&mutex_);
    }

    int fd() const { return fd_; }

    void cancel_pending() {
        pthread_mutex_lock(&mutex_);
        pending_ = {};
        pthread_mutex_unlock(&mutex_);
    }

    // Session publication can change process-wide environment strings used
    // by an in-flight scan. Draft writers also drain before slot retirement.
    void wait_idle() {
        pthread_mutex_lock(&mutex_);
        while (running_ || pending_.id) pthread_cond_wait(&wake_, &mutex_);
        pthread_mutex_unlock(&mutex_);
    }

    void stop() {
        pthread_mutex_lock(&mutex_);
        stopping_ = true;
        pthread_cond_signal(&wake_);
        pthread_mutex_unlock(&mutex_);
    }

    void submit(Request request) {
        pthread_mutex_lock(&mutex_);
        pending_ = std::move(request);
        pthread_cond_signal(&wake_);
        pthread_mutex_unlock(&mutex_);
    }

    Result take() {
        uint64_t count;
        while (read(fd_, &count, sizeof(count)) < 0 && errno == EINTR) {}
        pthread_mutex_lock(&mutex_);
        Result result = std::move(ready_);
        ready_ = {};
        pthread_mutex_unlock(&mutex_);
        return result;
    }

private:
    void run() {
        pthread_mutex_lock(&mutex_);
        for (;;) {
            while (!stopping_ && !pending_.id) pthread_cond_wait(&wake_, &mutex_);
            if (stopping_) break;
            Request job = std::move(pending_);
            pending_ = {};
            running_ = true;
            pthread_mutex_unlock(&mutex_);

            Result result = job.run();

            pthread_mutex_lock(&mutex_);
            running_ = false;
            pthread_cond_broadcast(&wake_);
            if (stopping_ || pending_.id) continue;
            ready_ = std::move(result);
            pthread_mutex_unlock(&mutex_);
            uint64_t one = 1;
            while (write(fd_, &one, sizeof(one)) < 0 && errno == EINTR) {}
            pthread_mutex_lock(&mutex_);
        }
        pthread_mutex_unlock(&mutex_);
    }

    int fd_{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    pthread_t thread_{};
    pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t wake_ = PTHREAD_COND_INITIALIZER;
    bool stopping_{}, running_{};
    Request pending_;
    Result ready_;
};

class WallpaperPreviewWidget final : public Widget {
public:
    WallpaperPreviewWidget() : Widget("WallpaperPreview") {
        theme_connection_ = ThemeManager::instance().changed.connect([this] {
            if (closed_ || (source_.path.empty() && !source_.embedded)) return;
            if (path_ == "auto" && theme_ == ThemeManager::instance().active_id() &&
                source_.path != default_wallpaper()) {
                set_path(path_, theme_);
            } else if (!(thumbnail() == requested_)) {
                request(true);
            }
        });
        Application::instance()->watch_fd(decoder_.fd(), [this] {
            auto result = decoder_.take();
            if (!result.id || result.id != generation_) return;
            pending_ = false;
            image_ = std::move(result.image);
            if (image_) source_ = std::move(result.source);
            update();
        });
    }

    ~WallpaperPreviewWidget() override { shutdown(); }

    void shutdown() {
        if (closed_) return;
        closed_ = true;
        ++generation_;
        ThemeManager::instance().changed.disconnect(theme_connection_);
        if (auto *app = Application::instance()) {
            app->cancel_timer(resize_timer_);
            app->unwatch_fd(decoder_.fd());
        }
        decoder_.stop();
    }

    void set_path(const std::string &path, const std::string &theme) {
        if (closed_) return;
        path_ = path;
        theme_ = theme;
        source_ = {};
        source_.path = path;
        if (path.empty() || path == "auto") {
            source_.path = theme == ThemeManager::instance().active_id() ? default_wallpaper() :
                theme == "light" ? "/usr/share/artwork/szpont-light.png" : "/usr/share/artwork/szpont-dark.png";
        }
        image_.reset();
        request(false);
    }

    bool valid() const { return bool(image_); }
    void set_embedded(const WallpaperSource &source) {
        source_ = source;
        path_ = source.destination;
        image_.reset();
        request(false);
    }
    const WallpaperSource &source() const { return source_; }

    bool validating() const { return pending_ && !image_; }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        if (!closed_ && (source_.embedded || !source_.path.empty()) && !(thumbnail() == requested_)) request(true);
    }

protected:
    void on_resize(ResizeEvent &event) override {
        Widget::on_resize(event);
        if (!closed_ && (source_.embedded || !source_.path.empty()) && !(thumbnail() == requested_)) request(true);
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        Rect frame{0, 0, width(), height()};
        painter.fill_rounded_rect(frame, theme.corner_radius_input(), theme.control_bg());
        if (!source_.embedded && source_.path.empty()) {
            painter.draw_text(frame, tr("No custom wallpaper in backup."), theme.default_font(), theme.text_secondary());
            return;
        }
        auto size = thumbnail();
        Rect thumb{ui_px(6), (height() - size.height) / 2, size.width, size.height};
        bool desktop = source_.embedded && source_.embedded->desktop_preview;
        if (desktop) thumb.x = (width() - size.width) / 2;
        const auto &resolved = source_.embedded ? source_.destination : source_.path;
        if (image_ && image_->width() == size.width && image_->height() == size.height) {
            painter.draw_bitmap(thumb.pos(), *image_);
        } else {
            painter.fill_rounded_rect(thumb, ui_px(6), theme.background());
        }
        painter.draw_rounded_rect(thumb, ui_px(6), theme.accent().with_opacity(0.6f), 1);
        if (desktop) return;

        int tx = thumb.right() + ui_px(12);
        int tw = std::max(10, width() - tx - ui_px(10));
        std::string base = resolved.substr(resolved.find_last_of('/') + 1);
        painter.draw_text({tx, ui_px(14), tw, ui_px(22)},
                          source_.embedded ? tr("Private wallpaper copy") :
                          (path_.empty() || path_ == "auto") ? tr("Theme Default (") + base + ")" : base,
                          theme.default_font(), theme.text_primary());
        painter.draw_text({tx, ui_px(38), tw, ui_px(18)},
                          pending_ ? tr("Loading wallpaper…") : image_ ? resolved : tr("Invalid or changed image"),
                          theme.caption_font(), pending_ || image_ ? theme.text_secondary() : theme.danger());
        painter.draw_rounded_rect(frame, theme.corner_radius_input(), theme.surface_border(), 1);
    }

private:
    Size thumbnail() const {
        if (source_.embedded && source_.embedded->desktop_preview) {
            const auto &image = source_.embedded->preview;
            double scale = std::min(double(std::max(1, width() - ui_px(12))) / image.width(),
                                    double(std::max(1, height() - ui_px(12))) / image.height());
            return {std::max(1, int(image.width() * scale)), std::max(1, int(image.height() * scale))};
        }
        return {std::clamp(width() * 42 / 100, ui_px(90), ui_px(176)),
                std::max(ui_px(54), height() - ui_px(12))};
    }

    void request(bool resize) {
        ++generation_;
        requested_ = thumbnail();
        auto *app = Application::instance();
        app->cancel_timer(resize_timer_);
        resize_timer_ = 0;
        pending_ = decoder_.fd() >= 0 && !source_.path.empty();
        if (source_.embedded) {
            const auto &thumb = source_.embedded->preview;
            image_ = std::make_unique<BitmapSurface>(requested_.width, requested_.height);
            for (int y = 0; y < requested_.height; ++y)
                for (int x = 0; x < requested_.width; ++x)
                    image_->set_pixel(x, y, thumb.get_pixel(x * thumb.width() / requested_.width,
                                                            y * thumb.height() / requested_.height));
        }
        if (pending_) {
            auto submit = [this] {
                resize_timer_ = 0;
                decoder_.submit({generation_, source_, requested_});
            };
            if (resize) resize_timer_ = app->set_timeout(120, submit);
            else submit();
        }
        update();
    }

    LatestWorker<WallpaperRequest> decoder_;
    WallpaperSource source_;
    uint64_t generation_{};
    TimerId resize_timer_{};
    ConnectionId theme_connection_{};
    Size requested_;
    bool pending_{}, closed_{};
    std::string path_{"auto"}, theme_;
    std::unique_ptr<BitmapSurface> image_;
};

class SidebarNavButton final : public Widget {
public:
    SidebarNavButton(Symbol icon, std::string title, std::string keywords)
        : Widget("SidebarNavButton"), icon_(icon), title_(std::move(title)), keywords_(SettingsLocale::search_key(
              title_ + " " + std::string(SettingsLocale::translate(title_, true)) + " " + keywords)) {
        set_focusable(true);
    }

    void set_active(bool active) {
        if (active_ == active) return;
        active_ = active;
        update();
    }

    bool matches(const std::string &query) const {
        if (query.empty()) return true;
        return keywords_.find(SettingsLocale::search_key(trim(query))) != std::string::npos;
    }

    const std::string &title() const { return title_; }
    Signal<> on_click;

protected:
    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        Rect r{0, 0, width(), height()};
        if (active_) {
            painter.fill_rounded_rect(r, theme.corner_radius_button(), theme.surface_active());
            painter.fill_rounded_rect({ui_px(3), ui_px(7), ui_px(3), std::max(4, height() - ui_px(14))},
                                      ui_px(2), theme.accent());
        } else if (hovered_) {
            painter.fill_rounded_rect(r, theme.corner_radius_button(), theme.surface_hover());
        }
        if (is_focused()) {
            painter.draw_rounded_rect(r, theme.corner_radius_button(), theme.accent().with_opacity(0.8f), 1);
        }
        int icon_sz = ui_px(17);
        int ix = ui_px(13);
        Color icon_col = active_ ? theme.accent() : theme.text_secondary();
        draw_symbol(painter, icon_, {ix, (height() - icon_sz) / 2, icon_sz, icon_sz}, icon_col);

        int tx = ix + icon_sz + ui_px(10);
        painter.draw_text({tx, 0, std::max(0, width() - tx - ui_px(8)), height()}, tr(title_),
                          theme.default_font(), active_ ? theme.text_primary() : theme.text_secondary(),
                          TextAlignment::Left, VerticalAlignment::Center);
    }

    void on_mouse_down(MouseEvent &event) override {
        if (event.button() == MouseButton::Left) {
            set_focus();
            on_click();
        }
    }

    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Return || event.keysym() == XK_KP_Enter || event.keysym() == XK_space) {
            event.accept();
            on_click();
        }
    }

private:
    Symbol icon_;
    std::string title_;
    std::string keywords_;
    bool active_{false};
};

std::string home_location(std::string path) {
    auto home = expand_dir("$HOME/");
    if (home.empty() || path.empty() || path.front() != '/') return "?";
    if (path == home) return "$HOME/";
    if (home == "/") return "$HOME" + path;
    if (path.rfind(home + "/", 0) == 0) path.replace(0, home.size(), "$HOME");
    return path;
}

// Pin the destination object, not its contents: documents may change during
// review. Reject symlink components even inside an otherwise portable HOME.
struct FolderTarget {
    std::string value;
    file_version_t identity{};

    bool probe(file_version_t &found) const {
        if (value == "$HOME/") return true;
        if (!valid_config_field(DocumentsDir, value)) return false;
        auto path = expand_dir(value);
        auto epoch = szpont_tree_epoch();
        for (size_t pos = 1; (pos = path.find('/', pos)) != path.npos; ++pos) {
            struct stat st{};
            if (lstat(path.substr(0, pos).c_str(), &st) || !S_ISDIR(st.st_mode)) return false;
        }
        int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return false;
        file_version_t named{};
        bool ok = !fversion(fd, &found) && found.filesystem && !access(path.c_str(), R_OK | W_OK | X_OK) &&
                  !szpont_lversion(path.c_str(), &named) && session_same_object(&named, &found);
        return !close(fd) && ok && epoch && epoch == szpont_tree_epoch();
    }

    bool matches() const {
        file_version_t current{};
        return probe(current) && (value == "$HOME/" || session_same_object(&identity, &current));
    }
};

struct DirectoryRequest {
    uint64_t id{};
    std::string path, selector;
    struct Result {
        uint64_t id{};
        std::string path, selector_data;
        ConfigBase profile;
        DirDefaults defaults;
        std::vector<std::string> children;
        file_version_t identity{};
        bool ok{};
    };

    Result run() const {
        Result result;
        result.id = id;
        result.path = path;
        if (!selector.empty()) {
            FileSnapshot account, dirs;
            auto root = path.substr(0, path.rfind('/'));
            if (!settings_config_root(getenv("HOME"), root.c_str(), SETTINGS_OPTIONAL) ||
                !account.capture(selector, 220) || !dirs.capture(path, 65536) || !account.matches(account.base))
                return result;
            result.defaults = dir_defaults();
            result.profile = ConfigDocument(DirsFile, dirs.data, dirs.base, result.defaults);
            result.selector_data = std::move(account.data);
            result.ok = result.profile.readable;
            return result;
        }

        DIR *dir = opendir(path.c_str());
        if (!dir) return result;
        if (fversion(dirfd(dir), &result.identity)) result.identity = {};
        for (;;) {
            errno = 0;
            auto entry = readdir(dir);
            if (!entry) { result.ok = !errno; break; }
            if (entry->d_name[0] == '.') continue;
            auto child = (path == "/" ? path : path + "/") + entry->d_name;
            struct stat st{};
            if (child.size() < 256 && !stat(child.c_str(), &st) && S_ISDIR(st.st_mode))
                result.children.push_back(std::move(child));
        }
        if (closedir(dir)) result.ok = false;
        std::sort(result.children.begin(), result.children.end());
        return result;
    }
};

Places::Mapping bookmark_mapping(const std::string &path, const std::string &selector) {
    auto saved = DirectoryRequest{0, path, selector}.run();
    if (!saved.ok || !settings_matches(path.c_str(), &saved.profile.version)) return {};
    Places::Mapping map{expand_dir("$HOME/"), {}};
    for (int i = 0; i < DirCount; ++i) map.roots[i] = expand_dir(saved.profile.displayed(DocumentsDir + i));
    return map;
}

// The registry's type order is fixed. Update row text in place so a live
// catalog refresh doesn't clear Ctrl/Shift marks or move the scroll position.
using AssociationIssues = std::map<std::string, XdgRegistry::DefaultAudit>;

std::string issue_reason(XdgRegistry::DefaultIssue issue) {
    using Issue = XdgRegistry::DefaultIssue;
    switch (issue) {
    case Issue::Ambiguous: return tr("Multiple defaults");
    case Issue::MissingDesktop: return tr("Missing .desktop file");
    case Issue::InvalidDesktop: return tr("Invalid .desktop file");
    case Issue::Hidden: return tr("Hidden application");
    case Issue::ProgramUnavailable: return tr("Program unavailable");
    case Issue::UnsupportedMime: return tr("Incompatible file type");
    case Issue::Removed: return tr("Association explicitly removed");
    case Issue::InvalidValue: return tr("Invalid desktop ID");
    }
    return tr("Unavailable");
}

std::string stored_label(const XdgRegistry::DefaultAudit &issue) {
    if (issue.stored.empty()) return tr("Empty value");
    // Malformed lists can span the whole profile. Bound the review layout.
    auto text = issue.stored.substr(0, 512);
    if (text.size() < issue.stored.size()) {
        while (!text.empty() && (issue.stored[text.size()] & 0xc0) == 0x80) text.pop_back();
        text += "…";
    }
    for (char &c : text) if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    return text;
}

class MimeList final : public ListBox {
public:
    MimeList() : rows_(XdgRegistry::document_types().size()) {
        set_multiple(true);
        set_selected(0);
    }
    void refresh(const XdgRegistry::Versions &versions, const XdgRegistry::Choices &drafts) {
        size_t i = 0;
        for (const auto &mime : XdgRegistry::document_types()) {
            auto &row = rows_[i++];
            row.title = type_label(mime);
            if (row.title != mime) row.title += "  •  " + mime;
            auto version = versions.find(mime);
            row.detail = version == versions.end() ? tr("Loading applications…") :
                tr(version->second.has_local_default() ? "Account choice" : "Inherited");
            if (auto draft = drafts.find(mime); draft != drafts.end())
                row.detail += "  →  " + (draft->second.empty() ? tr("Restore inheritance") : tr("Pin: ") + draft->second);
        }
        update();
    }
private:
    int item_count() const override { return static_cast<int>(rows_.size()); }
    const ListEntry &item_at(int i) const override { return rows_[i]; }
    std::vector<ListEntry> rows_;
};

// The periodic catalog refresh must not collapse Ctrl/Shift selections. Reset
// marks only when grouping changes the mapping from row indices to documents.
class TrialList final : public ListBox {
public:
    void refresh(std::vector<ListEntry> rows, const Trial::Batch &samples) {
        std::vector<std::string> paths;
        for (const auto &sample : samples) paths.push_back(sample.file.path);
        rows_ = std::move(rows);
        if (paths != paths_) {
            int focus = selected();
            auto it = focus < 0 ? paths.end() : std::find(paths.begin(), paths.end(), paths_[focus]);
            set_selected(paths.empty() ? -1 : it == paths.end() ? 0 : int(it - paths.begin()));
            paths_ = std::move(paths);
        }
        update();
    }
private:
    int item_count() const override { return static_cast<int>(rows_.size()); }
    const ListEntry &item_at(int i) const override { return rows_[i]; }
    std::vector<ListEntry> rows_;
    std::vector<std::string> paths_;
};

class SettingsCenter final : public Widget {
    // Construct the translation registry before any button() member initializer.
    std::vector<std::pair<std::shared_ptr<Button>, std::string>> buttons_;
public:
    SettingsCenter(SzpontUI::Window &win, const SettingsJournal &startup, const WallpaperSource *proposal, StartupRepair repair)
        : Widget("SettingsCenter"), window_(win), wallpaper_only_(proposal != nullptr) {
        repair_ = std::move(repair);
        const char *recovery = startup.notice;
        dirs_path_ = startup.path(SETTINGS_DIRS);
        desktop_path_ = startup.path(SETTINGS_DESKTOP);
        selector_path_ = startup.path(SETTINGS_XDG);
        for (size_t i = 0; i < backup_profiles_.size(); ++i) backup_profiles_[i].path = startup.path(i);
        // Load profiles & desktop defaults
        load_appearance(ThemeManager::instance().read_appearance());
        saved_region_ = session_settings(1);
        int profile_error = session_read_profile(getenv("HOME"), &saved_region_) ? errno : 0;
        polish_ui = uses_polish(saved_region_);
        if (profile_error && profile_error != ENOENT)
            set_status(tr("Cannot read profile. Showing system defaults."), true);
        pending_region_ = saved_region_;

        snapshot_ = collect_snapshot();

        search_->on_text_changed.connect([this](const std::string &q) { filter_tabs(q); });
        add_child(search_);

        const struct {
            Symbol icon;
            const char *title;
            const char *subtitle;
            const char *keywords;
        } tab_defs[] = {
            {Symbol::Palette,  "Appearance",       "Themes, emerald-turquoise accents, UI scaling, and wallpapers",
             "theme dark light accent turquoise emerald cyan scale wallpaper"
             " motyw ciemny jasny akcent kolor skala tapeta tło"},
            {Symbol::Desktop,  "Taskbar & Windows","Floating bottom taskbar layout, pinned apps, and window borders",
             "taskbar panel bottom floating align pinned window border radius corners shortcuts keyboard hotkeys skróty klawiszowe"
             " panel przypięte aplikacje ramki rogi wyrównanie pasek zadań"},
            {Symbol::Display,  "Display & Input",  "Graphics driver, display mode, keyboard repeat, pointer, and login",
             "display resolution gpu drm mouse pointer keyboard repeat delay rate login dpms idle sleep screen power"
             " ekran rozdzielczość grafika mysz wskaźnik klawiatura powtarzanie opóźnienie logowanie wygaszanie zasilanie"},
            {Symbol::Network,  "Network",          "Active interfaces, hostname, DNS resolvers, and system daemons",
             "network ip interface eth0 hostname dns resolv sshd httpd services"
             " sieć interfejs nazwa hosta usługi serwery"},
            {Symbol::Info,     "System & About",   "Hardware summary, memory usage, storage mounts, and OS version",
             "system about cpu ram memory uptime storage disk kernel version"
             " procesor pamięć dysk jądro wersja czas pracy monitor systemu"},
            {Symbol::Desktop, "Region & Language", "Regional settings for this account",
             "region language locale lang time zone timezone tz keyboard layout xkb polish warsaw login backup recovery kopia odzyskiwanie profiles profile regionalne repeat"
             " język strefa czasowa czas zegar warszawa klawiatura układ klawiatury polski"},
            {Symbol::File, "Default Apps", "Choose how this account opens files and folders",
             "default applications open with mime text editor nano images png jpeg bmp terminal emulator szponterm xterm"
             " trial test sample document próba sprawdź przykład dokument"
              " repair audit broken associations naprawa diagnostyka skojarzenia .desktop history undo historia cofnij"
             " file manager folders directories inode/directory szponter menedżer plików foldery katalogi"
             " aplikacje domyślne otwórz za pomocą dokumenty edytor tekstu obrazy dziedziczenie przypnij inherit pin"},
            {Symbol::Terminal, "Terminal", "Szponterm preferences for this account",
             "szponterm terminal font size palette color cursor blink history scrollback tabs status bar padding spacing shell"
             " sh zsh /etc/shells custom program czcionka rozmiar paleta kolory kursor historia karty pasek stanu powłoka odstępy własny program"},
            {Symbol::Desktop, "Startup Apps", "Choose what runs when you sign in to this account",
             "xdg autostart startup apps applications login session hidden"
             " aplikacje startowe uruchamianie logowanie sesja"},
            {Symbol::File, "User Folders", "Choose folder locations for this account",
             "xdg user-dirs documents downloads desktop pictures music videos folders directories "
             "dokumenty pobrane pulpit obrazy zdjęcia muzyka filmy katalogi foldery move migration przenieś migracja"},
            {Symbol::File, "Session presets", "Save drafts and compare selected sections before applying",
             "presets profile restore history compare session historia punkty zestawy sesja profil przywróć porównaj backup export import kopia eksport"},
            {Symbol::Info, "Active session", "Compare saved settings, current values and pending edits",
             "effective active session reapply inherited drift repair login restart language lang timezone tz keyboard repeat"
             " pointer acceleration threshold display topology randr x11 terminal mime default apps aktywna sesja ponów szkic"
             " dziedziczone rozbieżności napraw logowanie uruchom ponownie język strefa czasowa układ klawiatury powtarzanie"
             " mysz wskaźnik przyspieszenie próg ekran rozdzielczość topologia monitor profil konta domyślne aplikacje"},
            {Symbol::Info, "Privacy", "Clipboard history for this account",
             "privacy clipboard history copying pinned snippets prywatność schowek historia schowka kopiowanie przypięte fragmenty"},
            {Symbol::Info, "Review changes", "Apply and Revert affect only checked sections here.",
             "changes review unsaved draft apply revert zmiany przegląd szkic zastosuj cofnij"}
        };

        for (size_t i = 0; i < std::size(tab_defs); ++i) {
            auto btn = std::make_shared<SidebarNavButton>(tab_defs[i].icon, tab_defs[i].title, tab_defs[i].keywords);
            btn->on_click.connect([this, i]() { select_tab(i); });
            tab_buttons_.push_back(btn);
            tab_titles_.push_back(tab_defs[i].title);
            tab_subtitles_.push_back(tab_defs[i].subtitle);
            add_child(btn);
        }

        add_child(scroll_);

        defaults_btn_->on_click.connect([this]() { reset_defaults(); });
        revert_btn_->on_click.connect([this]() {
            if (active_tab_ == effective_tab_ || active_tab_ == privacy_tab_) return select_tab(review_tab_);
            if (wallpaper_only_) return window_.close();
            if (recovering()) return discard_interrupted();
            revert_changes();
            flush_draft();
        });
        apply_btn_->set_style(ButtonStyle::Primary);
        apply_btn_->on_click.connect([this]() {
            if (active_tab_ == effective_tab_) return reapply_effective();
            if (wallpaper_only_) {
                if (wallpaper_edited_ && wall_preview_->source().embedded) apply_sections(Look, true);
            } else recovering() ? restore_interrupted() : apply_all();
        });
        add_child(defaults_btn_);
        add_child(revert_btn_);
        add_child(apply_btn_);

        build_appearance_tab();
        build_desktop_tab();
        build_display_tab();
        build_network_tab();
        build_system_tab();
        build_region_tab();
        build_apps_tab();
        build_terminal_tab();
        build_startup_tab();
        build_dirs_tab();
        build_presets_tab();
        build_effective_tab();
        build_privacy_tab();
        review_tab_ = int(pages_.size());
        pages_.push_back(std::make_shared<TabPage>("ReviewPage"));
        mode_wait_->set_visible(false);
        add_child(mode_wait_);
        add_child(mode_dialog_);
        for (const auto &child : mode_dialog_->children()) {
            auto cancel = std::dynamic_pointer_cast<Button>(child);
            if (cancel && cancel->text() == "Cancel") buttons_.emplace_back(cancel, "Cancel");
        }
        mode_dialog_->on_dismissed.connect([this] {
            // DialogPanel dismisses before invoking the Keep callback.
            if (!preview_) return;
            window_.set_focus_scope(mode_wait_.get());
            Application::instance()->set_timeout(0, [this, serial = serial_] {
                if (preview_ && serial == serial_) decide_display(false);
            });
        });

        refresh_language();
        sync_controls_from_state();
        appearance_connection_ = ThemeManager::instance().appearance_changed.connect([this] {
            const auto &latest = ThemeManager::instance().appearance();
            if (saving_ || recovering() || latest == saved_app_) return;
            if (dirty_) {
                set_status(tr("External changes will be merged on Apply."));
                return;
            }
            load_appearance(latest);
            sync_appearance();
        });
        if (backup_worker_.fd() >= 0) Application::instance()->watch_fd(backup_worker_.fd(), [this] { backup_ready(); });
        // Choose the initial tab without reading a potentially large journal on the UI thread.
        if (auto home = getenv("HOME"))
            session_probe_name((std::string(home) + "/.config/szpontos/exports/.backup.journal").c_str(), &backup_log_);
        refresh_backup();
        // A viewer proposal is an isolated, volatile Appearance draft. Never
        // acquire, replace or discard the regular Settings recovery slot.
        draft_ready_ = !wallpaper_only_;
        if (draft_ready_ && (!draft_store_.open(interrupted_) || draft_store_.damaged_slot()))
            set_status(tr("Draft unreadable or unavailable."), true);
        if (draft_worker_.fd() >= 0) Application::instance()->watch_fd(draft_worker_.fd(), [this] {
            auto result = draft_worker_.take();
            if (result.id && result.id == draft_revision_ && !result.ok) draft_failed();
        });
        if (proposal) {
            search_->set_visible(false);
            defaults_btn_->set_visible(false);
            for (size_t i = 1; i < tab_buttons_.size(); ++i) tab_buttons_[i]->set_visible(false);
            tab_titles_[0] = "Wallpaper from SzpontView";
            tab_subtitles_[0] = "Apply saves a private copy for this account.";
            pending_app_.wallpaper = proposal->destination;
            wall_preview_->set_embedded(*proposal);
            sync_appearance();
            mark_dirty();
        }
        if (!proposal) {
            SettingsHistory::Store store;
            if (store.open_history()) store.read_import(import_log_);
        }
        select_tab(proposal ? 0 : recovering() ? review_tab_ : !repair_.id.empty() ? startup_tab_ :
                   (backup_log_.filesystem || import_log_.base.filesystem) ? presets_tab_ : 0);
        if (import_log_.base.filesystem) set_status(tr("Interrupted shortcut import. Review keyboard shortcuts below."), true);
        if (recovering() && !repair_.id.empty()) set_status(tr("Review the interrupted draft first.") + " · " + repair_.id);
        if (recovery) set_status(tr(recovery), true);
        // The desktop requests logout via the same WM_DELETE_WINDOW as close.
        window_.set_close_guard([this] {
            if (shortcut_timer_ || trial_launching_ || backup_busy_) return false;
            if (clipboard_job_ && clipboard_job_->save) return false;
            if (keyboard_trial_) {
                finish_keyboard(false);
                return false;
            }
            if (confirming_layout_) {
                display_reply(serial_, DisplayReply::Rejected);
                return false;
            }
            if (pending_mode_ && decision_ == Decision::Pending) {
                cancel_preview();
            } else if (!pending_mode_ && transaction_ && (transaction_->importing() || !transaction_->draft.mode.empty()) &&
                       transaction_->phase < Phase::Committing) {
                transaction_->resume(Phase::Undoing);
            }
            if (saving_ || migration_busy_ || migration_reload_ || pending_mode_ || mode_dialog_->is_visible()) return false;
            if (wallpaper_only_ || discard_ || !has_changes()) {
                drain_draft();
                if (!recovering() && draft_ready_ && draft_store_.pending() && !draft_store_.save({})) {
                    discard_ = false;
                    mode_dialog_->present(tr("Cannot update recovery draft."), tr("The draft may reappear next time."),
                        tr("Close anyway"), [this] { draft_ready_ = false; discard_ = true; window_.close(); });
                    return false;
                }
                draft_ready_ = false;
                if (picker_ && picker_->is_visible()) picker_->close();
                shutdown_catalog();
                wall_preview_->shutdown();
                backup_preview_->shutdown();
                return true;
            }
            flush_draft();
            mode_dialog_->present(tr("Save changes before closing?"),
                tr("This choice applies to all settings panels."), tr("Save all"), [this] { apply_all(true); },
                tr("Discard all"), [this] { discard_ = true; window_.close(); });
            return false;
        });
    }

    ~SettingsCenter() override {
        if (storage_worker_.fd() >= 0 && Application::instance()) Application::instance()->unwatch_fd(storage_worker_.fd());
        if (backup_worker_.fd() >= 0 && Application::instance()) Application::instance()->unwatch_fd(backup_worker_.fd());
        X11Backend::instance().set_raw_event_filter({});
        if (shortcut_timer_ && Application::instance()) Application::instance()->cancel_timer(shortcut_timer_);
        if (clipboard_timer_ && Application::instance()) Application::instance()->cancel_timer(clipboard_timer_);
        if (keyboard_trial_) restore_input();
        if (draft_worker_.fd() >= 0 && Application::instance()) Application::instance()->unwatch_fd(draft_worker_.fd());
        if (draft_timer_ && Application::instance()) Application::instance()->cancel_timer(draft_timer_);
        shutdown_catalog();
        if (dir_worker_.fd() >= 0 && Application::instance()) Application::instance()->unwatch_fd(dir_worker_.fd());
        if (migration_worker_.fd() >= 0 && Application::instance()) Application::instance()->unwatch_fd(migration_worker_.fd());
        if (transaction_ && Application::instance()) Application::instance()->cancel_timer(save_timer_);
        ThemeManager::instance().appearance_changed.disconnect(appearance_connection_);
        TerminalProfiles::instance().changed.disconnect(terminal_connection_);
    }

    void refresh_live_stats() {
        trial_children_.erase(std::remove_if(trial_children_.begin(), trial_children_.end(), [](pid_t pid) {
            auto result = waitpid(pid, nullptr, WNOHANG);
            return result > 0 || (result < 0 && errno == ECHILD);
        }), trial_children_.end());
        if (trial_launching_) return;
        if (!window_.is_visible() || saving_ || pending_mode_ || keyboard_trial_ || mode_dialog_->is_visible()) return;
        check_activation();
        if (active_tab_ == privacy_tab_) return refresh_clipboard();
        if (active_tab_ == display_tab_) {
            auto state = recovery_state();
            if (state.sequence != approval_.reviewed.sequence || (state.safe && !approval_.directory.filesystem))
                refresh_modes();
            return;
        }
        if (active_tab_ == effective_tab_ && checking_terminal_) {
            checking_terminal_ = false;
            bool ok = TerminalProfiles::instance().current() == observed_terminal_;
            select_tab(effective_tab_);
            return set_status(tr(ok ? "Settings applied." : "Not applied"), !ok);
        }
        if (active_tab_ == effective_tab_) {
            read_effective(true);
            if (!catalog_pending_) refresh_catalog();
            return;
        }
        if (active_tab_ == apps_tab_ || active_tab_ == startup_tab_) {
            if (!catalog_pending_) refresh_catalog();
            return;
        }
        if (active_tab_ != system_tab_) return;
        request_storage();
    }

    LatestWorker<StorageRequest> storage_worker_;
    uint64_t storage_id_{};
    bool measuring_{};
    std::shared_ptr<SectionCard> save_card_;
    std::shared_ptr<ListBox> save_list_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> storage_refresh_, storage_open_, storage_move_;

    const SaveLocation *selected_location() const {
        int i = save_list_->selected();
        return i >= 0 && size_t(i) < snapshot_.locations.size() ? &snapshot_.locations[i] : nullptr;
    }

    void request_storage() {
        if (saving_ || measuring_ || storage_worker_.fd() < 0) return;
        measuring_ = true;
        storage_refresh_->set_enabled(false);
        storage_worker_.submit({++storage_id_, dirs_path_, selector_path_});
    }

    void show_location() {
        auto row = selected_location();
        storage_open_->set_enabled(row && !row->open_path.empty());
        storage_open_->set_text(tr(row && !row->open_path.empty() && row->open_path != row->path ? "Open parent" : "Open folder"));
        storage_move_->set_enabled(row && row->folder >= 0 && !row->disabled && !row->probe.error &&
                                   row->probe.version.filesystem && !row->probe.linked);
        std::vector<StorageRow> details;
        if (row) {
            auto extra = row->mount;
            if (!row->open_path.empty() && row->open_path != row->path) extra = tr("Open parent") + ": " + row->open_path;
            details.push_back({row->path.empty() ? tr(row->label) : row->path, row->status(), extra});
            const auto &p = row->probe;
            if (!row->disabled && !p.error) {
                auto blocks = p.blocks_known() ? std::to_string(p.fs.f_bavail) : tr("No data");
                auto nodes = p.inodes_known() ? std::to_string(p.fs.f_favail) : tr("No data");
                auto create = tr(p.write_error == EACCES || p.write_error == EPERM || row->unsafe ? "Permission denied" :
                    p.readonly() || row->mount_ro ? "Read-only" :
                    p.write_error || !row->supported || !p.counters ? "Access unknown" : "Permitted");
                auto replace = create;
                if (!p.write_error && !row->mount_ro && !p.readonly() && !row->unsafe && row->supported && p.counters) {
                    if (p.linked) replace = tr("Linked folder");
                    else if (!p.version.filesystem || !p.browse) replace = tr("Access unknown");
                    else if (row->restricted()) replace = tr("Only own files");
                }
                details.push_back({tr("User blocks: ") + blocks + "   ·   " + tr("Free inodes: ") + nodes,
                                   tr("Create: ") + create, tr("Atomic replacement: ") + replace});
            }
        }
        save_card_->replace_storage(details);
        if (active_tab_ == system_tab_)
            scroll_->set_content_height(pages_[system_tab_]->layout_cards(scroll_->viewport_width()));
    }

    void storage_ready() {
        auto result = storage_worker_.take();
        if (!result.id || result.id != storage_id_) return;
        measuring_ = false;
        storage_refresh_->set_enabled(true);
        if (saving_ || active_tab_ != system_tab_) return;
        std::string prior = selected_location() ? selected_location()->label : "";
        snapshot_ = std::move(result.snapshot);
        std::vector<StorageRow> volumes;
        if (snapshot_.storage_error) volumes.push_back({"/proc/mounts", tr(snapshot_.storage_error)});
        for (const auto &volume : snapshot_.storage) volumes.push_back(measure_volume(volume));
        memory_card_->replace_storage(volumes);
        std::vector<ListEntry> entries;
        int selected = -1, first_issue = -1;
        for (const auto &row : snapshot_.locations) {
            if (first_issue < 0 && row.problem()) first_issue = int(entries.size());
            if (prior == row.label) selected = int(entries.size());
            entries.push_back({tr(row.label), row.status(), {}});
        }
        if (entries.empty()) entries.push_back({tr("Write diagnostics"), tr("Mounts changed. Refreshing…"), {}});
        save_list_->set_entries(std::move(entries), true);
        if (selected < 0) selected = std::max(0, first_issue);
        if (save_list_->selected() != selected) save_list_->set_selected(selected, false);
        show_location();
        if (mem_bar_ && snapshot_.mem_total_kb > 0) {
            mem_bar_->set_value(static_cast<float>(snapshot_.mem_used_kb) /
                                static_cast<float>(snapshot_.mem_total_kb));
        }
        if (mem_label_) {
            mem_label_->set_font(current_theme().caption_font());
            mem_label_->set_color(current_theme().text_secondary());
            mem_label_->set_text(format_kb(snapshot_.mem_used_kb) + tr(" used of ") +
                                 format_kb(snapshot_.mem_total_kb) + "  (" +
                                 format_kb(snapshot_.mem_free_kb) + tr(" free)"));
        }
        if (uptime_label_) {
            uptime_label_->set_font(current_theme().default_font());
            uptime_label_->set_text_alignment(TextAlignment::Right);
            uptime_label_->set_text(format_uptime(snapshot_.uptime_sec));
        }
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        mode_wait_->arrange({0, 0, width(), height()});
        mode_dialog_->arrange({0, 0, width(), height()});
        const int sb_w = std::clamp(width() * 26 / 100, ui_px(172), ui_px(228));
        const int pad = ui_px(14);
        const int row = ThemeManager::instance().control_height();
        const int gap = ui_px(6);

        sidebar_rect_ = {0, 0, sb_w, height()};
        search_->arrange({pad, ui_px(62), sb_w - 2 * pad, row});

        int y = ui_px(62) + row + ui_px(12);
        const int step = std::clamp((height() - y - ui_px(36)) / int(tab_buttons_.size()), ui_px(28), ui_px(38) + gap);
        for (size_t i = 0; i < tab_buttons_.size(); ++i) {
            if (tab_buttons_[i]->is_visible()) {
                tab_buttons_[i]->arrange({pad, y, sb_w - 2 * pad, std::min(step, ui_px(38))});
                y += step;
            }
        }

        const int content_x = sb_w;
        const int content_w = std::max(ui_px(200), width() - sb_w);
        header_rect_ = {content_x, 0, content_w, ui_px(62)};
        footer_rect_ = {content_x, height() - ui_px(56), content_w, ui_px(56)};

        int btn_w = ui_px(88);
        int btn_h = ThemeManager::instance().control_height();
        int btn_y = footer_rect_.y + (footer_rect_.height - btn_h) / 2;
        int rx = width() - pad - btn_w;
        apply_btn_->arrange({rx, btn_y, btn_w, btn_h});
        rx -= btn_w + ui_px(8);
        revert_btn_->arrange({rx, btn_y, btn_w, btn_h});
        rx -= btn_w + ui_px(8);
        defaults_btn_->arrange({rx, btn_y, btn_w, btn_h});
        status_rect_ = {content_x + pad, footer_rect_.y, std::max(40, rx - content_x - pad * 2), footer_rect_.height};

        Rect scroll_rect{content_x, header_rect_.bottom(), content_w,
                         std::max(ui_px(80), footer_rect_.y - header_rect_.bottom())};
        scroll_->arrange(scroll_rect);
        if (active_tab_ >= 0 && static_cast<size_t>(active_tab_) < pages_.size()) {
            auto &page = browse_index_ >= 0 ? browser_page_ : pages_[active_tab_];
            int ch = page->layout_cards(scroll_->viewport_width());
            scroll_->set_content_height(ch);
        }
    }

protected:
    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, theme.background());

        // Sidebar
        painter.fill_rect(sidebar_rect_, theme.surface());
        painter.fill_rect({sidebar_rect_.right() - 1, 0, 1, height()}, theme.surface_border());

        int pad = ui_px(14);
        int logo = ui_px(26);
        painter.draw_bitmap({pad, ui_px(18)}, app_icon("szpont", "szpont", logo));
        painter.draw_text({pad + logo + ui_px(10), ui_px(14), sidebar_rect_.width - pad * 2 - logo - ui_px(10), ui_px(22)},
                          tr("System Settings"), theme.title_font().with_size(ui_px(16)), theme.text_primary());
        painter.draw_text({pad + logo + ui_px(10), ui_px(36), sidebar_rect_.width - pad * 2 - logo - ui_px(10), ui_px(16)},
                          tr("SzpontOS Control Center"), theme.caption_font(), theme.text_secondary());

        // Sidebar user badge
        std::string user_info = std::string(geteuid() == 0 ? tr("root (Admin)") : (getenv("USER") ? getenv("USER") : "szpont")) +
                                "  ·  " + snapshot_.os_name;
        painter.draw_text({pad, height() - ui_px(32), sidebar_rect_.width - 2 * pad, ui_px(20)},
                          user_info, theme.caption_font(), theme.text_muted());

        // Header
        painter.fill_rect(header_rect_, theme.background());
        painter.fill_rect({header_rect_.x, header_rect_.bottom() - 1, header_rect_.width, 1}, theme.surface_border());
        if (active_tab_ >= 0 && static_cast<size_t>(active_tab_) < tab_titles_.size()) {
            painter.draw_text({header_rect_.x + ui_px(16), ui_px(10), header_rect_.width - ui_px(150), ui_px(24)},
                              tr(tab_titles_[active_tab_]), theme.title_font(), theme.text_primary());
            painter.draw_text({header_rect_.x + ui_px(16), ui_px(36), header_rect_.width - ui_px(150), ui_px(18)},
                              recovering() ? tr("Restore only stages changes. Apply saves them.") : tr(tab_subtitles_[active_tab_]),
                              theme.caption_font(), theme.text_secondary());
        }
        if (has_changes()) {
            int pw = ui_px(136), ph = ui_px(24);
            Rect pill{header_rect_.right() - pw - ui_px(16), (header_rect_.height - ph) / 2, pw, ph};
            painter.fill_rounded_rect(pill, ph / 2, theme.warning().with_opacity(0.18f));
            painter.draw_rounded_rect(pill, ph / 2, theme.warning().with_opacity(0.75f), 1);
            painter.draw_text(pill, tr("Unsaved changes"), theme.caption_font(), theme.warning(),
                              TextAlignment::Center, VerticalAlignment::Center);
        }

        // Footer
        painter.fill_rect(footer_rect_, theme.surface());
        painter.fill_rect({footer_rect_.x, footer_rect_.y, footer_rect_.width, 1}, theme.surface_border());
        painter.draw_text(status_rect_, status_, theme.caption_font(),
                          status_error_ ? theme.danger() : theme.success(),
                          TextAlignment::Left, VerticalAlignment::Center);
    }

private:
    void mark_dirty(bool appearance = true) {
        if (migration_.state == "preview" && dirs_dirty()) discard_move_preview();
        schedule_draft();
        if (appearance && catalog_pending_ && catalog_view_ == CatalogView::Defaults) invalidate_catalog();
        // A delayed widget callback (e.g. paste) can outlive the focus change.
        if (transaction_) ++generation_;
        if (appearance) dirty_ = !(appearance_draft() == saved_app_) || (wallpaper_edited_ && wall_copy_->is_checked());
        if (sys_dirty_ || login_dirty_) {
            auto fields = config_fields();
            auto changed = [&](int file) {
                for (const auto &[key, value] : fields[file])
                    if (value != config_base_[file].displayed(key)) return true;
                return false;
            };
            if (sys_dirty_) sys_dirty_ = changed(HostFile) || changed(ResolverFile) || changed(ServicesFile);
            if (login_dirty_) login_dirty_ = changed(LoginFile);
        }
        update(header_rect_);
    }

    bool terminal_dirty() const { return !(terminal_.draft() == saved_terminal_); }

    bool has_changes() const {
        return !review_imports_.empty() || dirty_ || sys_dirty_ || login_dirty_ || terminal_dirty() || region_dirty_ || display_input_changed() ||
               dirs_dirty() || emulator_draft_ || viewer_draft_ || editor_draft_ || clip_draft_ || search_draft_ ||
               catalogs_[0].draft || catalogs_[1].draft || bookmark_draft_ || workspace_draft_ || !app_drafts_.empty() ||
               shortcut_draft_ || !rule_edit_.changes.empty() || !startup_drafts_.empty() || !mode_key_.empty();
    }

    void preview_terminal() {
        for (auto &[model, view] : terminal_choices_) view->set_selected(model->selected(), false);
        terminal_preview_->set_preview(terminal_.draft(),
            "\033[1;32mszpont\033[0m:\033[36m~\033[0m $ echo UTF-8\r\n"
            "Zażółć gęślą jaźń\r\n\033[1;32mszpont\033[0m:\033[36m~\033[0m $ ");
    }

    void reload_terminal() {
        saved_terminal_ = TerminalProfiles::instance().read();
        terminal_.load(saved_terminal_);
        preview_terminal();
        update(header_rect_);
    }

    void build_terminal_tab() {
        terminal_tab_ = static_cast<int>(pages_.size());
        auto page = std::make_shared<TabPage>("TerminalPage");
        auto card = std::make_shared<SectionCard>("Szponterm", "Appearance and history apply to all open tabs.");
        card->add_full_widget(terminal_preview_, 180);
        // TerminalControls serializes its option strings. Keep those canonical
        // and forward only indices from the localized controls.
        for (const auto &row : terminal_.rows()) {
            if (auto model = std::dynamic_pointer_cast<SegmentedControl>(row.control)) {
                auto view = std::make_shared<SegmentedControl>();
                terminal_choices_.emplace_back(model, view);
                view->on_selected.connect([model](int i) { model->set_selected(i, true); });
                card->add_row(row.label, {}, view);
            } else card->add_row(row.label, {}, row.control);
        }
        page->add_card(card);
        pages_.push_back(page);
        reload_terminal();
        terminal_.changed.connect([this] { preview_terminal(); mark_dirty(false); });
        terminal_connection_ = TerminalProfiles::instance().changed.connect([this] {
            if (saving_ || recovering()) return;
            if (!terminal_dirty()) reload_terminal();
            else if (!(terminal_.draft() == TerminalProfiles::instance().current()))
                set_status(tr("Terminal changed elsewhere. Apply to merge changes."));
        });
    }

    void set_status(std::string msg, bool error = false) {
        status_ = std::move(msg);
        status_error_ = error;
        update(footer_rect_);
    }

    void filter_tabs(const std::string &query) {
        int first_match = -1;
        for (size_t i = 0; i < tab_buttons_.size(); ++i) {
            bool vis = tab_buttons_[i]->matches(query);
            tab_buttons_[i]->set_visible(vis);
            if (vis && first_match < 0) first_match = static_cast<int>(i);
        }
        if (first_match >= 0 && !tab_buttons_[active_tab_]->is_visible()) {
            select_tab(first_match);
        }
        arrange(bounds());
        update();
    }

    void select_tab(int idx) {
        if (trial_launching_) return;
        if (recovering() && idx != review_tab_) return set_status(tr("Review the interrupted draft first."), true);
        if (idx < 0 || static_cast<size_t>(idx) >= pages_.size()) return;
        if (browse_index_ >= 0) {
            ++dir_request_;
            browse_index_ = -1;
        }
        invalidate_catalog();
        clear_catalog_error();
        if (active_tab_ == apps_tab_ || idx == apps_tab_) set_status({});
        active_tab_ = idx;
        if (idx == display_tab_) refresh_modes();
        checking_terminal_ = false;
        if (idx == effective_tab_) read_effective();
        if (idx == privacy_tab_) refresh_clipboard();
        if (idx == desktop_tab_ && !shortcut_timer_) read_shortcuts();
        if (idx == apps_tab_) load_mime_history();
        update_actions(idx);
        refresh_catalog(false, false, idx == apps_tab_);
        for (size_t i = 0; i < tab_buttons_.size(); ++i) {
            tab_buttons_[i]->set_active(static_cast<int>(i) == idx);
        }
        if (idx == review_tab_) recovering() ? build_interrupted() : build_review();
        scroll_->set_content(pages_[idx]);
        if (idx == region_tab_) {
            refresh_regions(region_name_);
            refresh_recovery();
        }
        if (idx == presets_tab_) {
            refresh_backup();
            refresh_history();
            if (portable_) preview_preset();
            else reload_presets(selected_preset());
        }
        if (idx == system_tab_) refresh_live_stats();
        int ch = pages_[idx]->layout_cards(scroll_->viewport_width());
        scroll_->set_content_height(ch);
        update();
    }

    void update_actions(int idx) {
        apply_btn_->set_visible(idx != privacy_tab_);
        if (idx == effective_tab_ || idx == privacy_tab_) {
            defaults_btn_->set_text(tr("Refresh"));
            revert_btn_->set_text(tr("Review"));
            apply_btn_->set_text(tr("Reapply"));
            return;
        }
        apply_btn_->set_enabled(true);
        apply_btn_->set_text(tr(recovering() ? "Restore" : "Apply"));
        defaults_btn_->set_text(idx == review_tab_ ? tr("Select all") : idx == presets_tab_ ? tr("Refresh") :
                                idx == apps_tab_ || idx == startup_tab_ ? tr("Reset") : tr("Defaults"));
        revert_btn_->set_text(wallpaper_only_ ? tr("Cancel") : recovering() || idx == apps_tab_ ? tr("Discard") :
            idx == terminal_tab_ || idx == startup_tab_ ? tr("Reload") : tr("Revert"));
    }

    void refresh_language() {
        terminal_.set_translator(tr);
        window_.set_title(tr("System Settings"));
        search_->set_placeholder(tr("Search settings…"));
        pin_search_->set_placeholder(tr("Search by name or desktop ID…"));
        for (auto &[button, key] : buttons_) button->set_text(tr(key));
        show_migration();
        pin_mode_->set_options(polish_ui ? std::vector<std::string>{"Z kopii", "Zachowaj lokalne", "Dziedzicz"}
                                         : std::vector<std::string>{"Backup pins", "Keep local order", "Inherit"});
        replace_pin_->set_text(polish_ui ? "Zastąp" : "Replace");
        skip_pin_->set_text(polish_ui ? "Pomiń" : "Skip");
        if (backup_state_) backup_state_->set_text(tr(backup_message_));
        if (export_backup_ && (prepared_ || relocatable_bytes_)) export_backup_->set_text(tr("Choose destination"));
        if (point_export_) show_point_parts(point_parts_->selected());
        show_calc_export(calc_exports_->selected(), false);
        show_calc_import(calc_rows_->selected());
        show_document_export(document_exports_->selected());
        show_document_import(document_rows_->selected());
        update_actions(active_tab_);
        accent_seg_->set_options({"Auto", tr("Turq"), tr("Emerald"), tr("Cyan"), tr("Teal")});
        wall_preset_seg_->set_options({tr("Theme Auto"), tr("Szpont Dark"), tr("Szpont Light"), tr("Classic")});
        taskbar_align_seg_->set_options({tr("Center"), tr("Left")});
        language_->set_options({"C", tr("English"), "Polski"});
        zone_search_->set_placeholder(tr("Search time zones…"));
        if (active_tab_ == region_tab_) refresh_recovery();
        filter_zones();
        show_emulators();
        show_apps();
        std::vector<std::string> times;
        for (int minutes : session_dpms_minutes) times.push_back(power_label(minutes));
        power_timeout_->set_options(std::move(times));
        input_card_->set_detail(delay_slider_.get(), delay_label(pending_region_.input));
        input_card_->set_detail(rate_slider_.get(), rate_label(pending_region_.input));
        for (auto &[model, view] : terminal_choices_) {
            std::vector<std::string> labels;
            for (const auto &key : model->options()) labels.push_back(tr(key));
            view->set_options(std::move(labels));
            view->set_selected(model->selected(), false);
        }
        std::vector<ListEntry> entries;
        for (const auto &t : themes_list_)
            entries.push_back({tr(t.name), tr(t.id == "dark" ? "Emerald obsidian dark" : "Crisp mint-teal light"), {}});
        theme_listbox_->set_entries(std::move(entries), true);
    }

    void apply_language(const session_settings_t &region) {
        if (polish_ui == uses_polish(region)) return;
        polish_ui = uses_polish(region);
        refresh_language();
        refresh_modes();
        int available = available_list_->selected();
        refresh_pins(pinned_list_->selected());
        available_list_->set_selected(available, false);
        show_startup_list();
        update();
    }

    void build_appearance_tab() {
        auto page = std::make_shared<TabPage>("AppearancePage");
        auto theme_card = std::make_shared<SectionCard>("Theme & Colors", "Select base theme, emerald-turquoise accent tint, and UI scaling");
        themes_list_ = ThemeManager::instance().themes();
        theme_listbox_->on_selected.connect([this](int index) {
            if (index >= 0 && static_cast<size_t>(index) < themes_list_.size()) {
                pending_app_.theme = themes_list_[index].id;
                if (pending_app_.wallpaper == "auto") select_wallpaper("auto");
                else mark_dirty();
            }
        });
        theme_card->add_full_widget(theme_listbox_, 86);

        swatches_ = std::make_shared<ThemeSwatchesWidget>();
        theme_card->add_full_widget(swatches_, 30);

        accent_seg_->on_selected.connect([this](int idx) {
            static constexpr const char *accents[] = {"auto", "turquoise", "emerald", "cyan", "teal"};
            pending_app_.accent = accents[std::clamp(idx, 0, 4)];
            mark_dirty();
        });
        theme_card->add_row("Accent Tint", "Override highlight hue across buttons and borders", accent_seg_);

        scale_seg_->set_options({"100%", "125%", "150%", "200%"});
        scale_seg_->on_selected.connect([this](int idx) {
            static constexpr int scales[] = {100, 125, 150, 200};
            pending_app_.scale = scales[std::clamp(idx, 0, 3)];
            mark_dirty();
        });
        theme_card->add_row("UI Scale", "Global scaling for fonts, controls, and icons", scale_seg_);
        theme_card->set_visible(!wallpaper_only_);
        page->add_card(theme_card);

        auto wall_card = std::make_shared<SectionCard>("Desktop Wallpaper", wallpaper_only_ ?
            "Fill screen · centered crop" : "Preview and choose background artwork");
        wall_preview_ = std::make_shared<WallpaperPreviewWidget>();
        wall_card->add_full_widget(wall_preview_, wallpaper_only_ ? 320 : 96);
        if (wallpaper_only_) {
            page->add_card(wall_card);
            pages_.push_back(page);
            return;
        }

        wall_preset_seg_->on_selected.connect([this](int idx) {
            static constexpr const char *paths[] = {
                "auto",
                "/usr/share/artwork/szpont-dark.png",
                "/usr/share/artwork/szpont-light.png",
                "/usr/share/artwork/wallpaper.jpg"
            };
            select_wallpaper(paths[std::clamp(idx, 0, 3)]);
        });
        wall_card->add_row("Preset Artwork", "Quickly switch between built-in wallpapers", wall_preset_seg_);

        browse_wall_btn_->on_click.connect([this]() {
            picker_ = std::make_shared<FilePicker>(
                tr("Choose wallpaper"), false,
                pending_app_.wallpaper == "auto" ? "/usr/share/artwork" : pending_app_.wallpaper, &window_);
            picker_->on_path.connect([this](const std::string &path) {
                select_wallpaper(path, true);
            });
            picker_->show();
        });
        wall_card->add_row("Custom Image", "Browse for any PNG or JPEG file on disk", browse_wall_btn_);
        wall_copy_->on_toggled.connect([this](bool) {
            wallpaper_edited_ = true;
            mark_dirty();
        });
        wall_card->add_row("Copy to account", "Keep the wallpaper when the source drive is removed", wall_copy_);
        page->add_card(wall_card);

        pages_.push_back(page);
    }

    void filter_catalog() {
        const auto query = lower_str(trim(pin_search_->text()));
        std::vector<ListEntry> rows;
        available_ids_.clear();
        for (const auto &app : catalog_) {
            if (std::find(pin_ids_.begin(), pin_ids_.end(), app.id) != pin_ids_.end()) continue;
            if (!query.empty() && lower_str(app.name + " " + app.generic_name + " " + app.id + ".desktop").find(query)
                                      == std::string::npos) continue;
            available_ids_.push_back(app.id);
            rows.push_back({app.name, app.id + ".desktop", app.icon});
        }
        if (rows.empty()) rows.push_back({tr("No matching unpinned applications"), {}, {}});
        available_list_->set_entries(std::move(rows));
        pin_btn_->set_enabled(!available_ids_.empty());
    }

    void update_pin_actions(int index) {
        bool selected = index >= 0 && index < static_cast<int>(pin_ids_.size());
        unpin_btn_->set_enabled(selected);
        up_btn_->set_enabled(selected && index > 0);
        down_btn_->set_enabled(selected && index + 1 < static_cast<int>(pin_ids_.size()));
    }

    void refresh_pins(int selected) {
        pin_ids_ = split_csv(pending_app_.pinned_apps);
        std::vector<ListEntry> rows;
        for (const auto &id : pin_ids_) {
            const auto *app = XdgRegistry::find_by_id(catalog_, id);
            if (app && app->id == id) rows.push_back({app->name, id + ".desktop", app->icon});
            else rows.push_back({id, tr("Unavailable"), {}});
        }
        if (rows.empty()) rows.push_back({tr("No pinned applications"), {}, {}});
        pinned_list_->set_entries(std::move(rows), true);
        pinned_list_->set_selected(std::max(0, selected));
        update_pin_actions(pinned_list_->selected());
        filter_catalog();
    }

    void edit_pins(const std::vector<std::string> &ids, int selected) {
        local_pins_.reset();
        pending_app_.pinned_apps = join_csv(ids);
        // An empty override must suppress the desktop defaults on next login.
        pending_app_.has_pinned_apps = true;
        refresh_pins(selected);
        mark_dirty();
    }

    void pin_selected() {
        int index = available_list_->selected();
        if (index < 0 || index >= static_cast<int>(available_ids_.size())) return;
        auto ids = pin_ids_;
        ids.push_back(available_ids_[index]);
        // Reject IDs that cannot round-trip through the panel's CSV parser.
        Appearance candidate;
        candidate.has_pinned_apps = true;
        candidate.pinned_apps = join_csv(ids);
        SzpontDesktop::DesktopConfig parsed;
        parsed.pinned_apps.clear();
        parsed.apply(candidate);
        if (parsed.pinned_apps != ids || candidate.pinned_apps.size() > 1024) {
            set_status(tr("Cannot pin: invalid desktop ID or taskbar list too long."), true);
            return;
        }
        edit_pins(ids, static_cast<int>(ids.size()) - 1);
    }

    void move_pin(int offset) {
        int index = pinned_list_->selected();
        int target = index + offset;
        int count = static_cast<int>(pin_ids_.size());
        if (index < 0 || index >= count || target < 0 || target >= count) return;
        auto ids = pin_ids_;
        std::swap(ids[index], ids[target]);
        edit_pins(ids, target);
    }

    int privacy_tab_{-1};
    TimerId clipboard_timer_{};
    const std::string clipboard_profile_{ClipboardPrefs::clipboard_profile()};
    const std::string clipboard_directory_{ProfileIO::profile_directory()};
    ClipboardPrefs::Transaction clipboard_state_;
    std::shared_ptr<ClipboardPrefs::PreferenceJob> clipboard_job_;
    std::shared_ptr<SectionCard> privacy_card_;
    std::shared_ptr<Button> enable_history_, disable_history_;
    enum class ClipboardNotice { Normal, Conflict, SaveFailed };
    ClipboardNotice clipboard_notice_{};

    void show_clipboard() {
        const bool ready = !clipboard_job_ && clipboard_state_.state == ClipboardPrefs::Preference::Ready;
        enable_history_->set_enabled(ready && !clipboard_state_.enabled);
        disable_history_->set_enabled(ready && clipboard_state_.enabled);
        privacy_card_->update();
    }

    void refresh_clipboard(std::optional<bool> edit = std::nullopt) {
        if (clipboard_job_ || (edit && (clipboard_state_.state != ClipboardPrefs::Preference::Ready ||
                                        clipboard_state_.enabled == *edit))) return;
        clipboard_job_ = ClipboardPrefs::start(clipboard_profile_, clipboard_directory_, clipboard_state_, edit);
        if (!clipboard_job_) {
            if (edit) clipboard_notice_ = ClipboardNotice::SaveFailed;
            clipboard_state_ = {};
            return show_clipboard();
        }
        show_clipboard();
        clipboard_timer_ = Application::instance()->set_interval(80, [this] {
            if (!clipboard_job_->done) return;
            Application::instance()->cancel_timer(clipboard_timer_);
            clipboard_timer_ = 0;
            auto job = std::move(clipboard_job_);
            // A conflicting edit is never replayed against the new revision.
            if (job->result.state != ClipboardPrefs::Preference::Ready) {
                if (job->save) clipboard_notice_ = ClipboardNotice::SaveFailed;
            } else if (job->save) {
                clipboard_notice_ = job->result.superseded || job->result.enabled != *job->save
                    ? ClipboardNotice::Conflict : ClipboardNotice::Normal;
            } else if (clipboard_state_.state == ClipboardPrefs::Preference::Ready &&
                       !job->result.matches(clipboard_state_)) clipboard_notice_ = ClipboardNotice::Conflict;
            clipboard_state_ = job->result;
            show_clipboard();
        });
    }

    void build_privacy_tab() {
        privacy_tab_ = int(pages_.size());
        auto page = std::make_shared<TabPage>("PrivacyPage");
        privacy_card_ = std::make_shared<SectionCard>("Clipboard history", "Changes are saved immediately for this account.");
        privacy_card_->add_dynamic_row([this]() -> std::pair<std::string, std::string> {
            if (clipboard_job_ && clipboard_job_->save)
                return {tr("Saving clipboard preference…"), tr("Waiting for confirmation.")};
            if (clipboard_state_.state != ClipboardPrefs::Preference::Ready) {
                if (clipboard_job_) return {tr("Checking clipboard history…"), tr("Waiting for confirmation.")};
                return {tr("Clipboard preference unconfirmed"), tr("Check the account profile and refresh.")};
            }
            const char *detail = "The desktop checks this setting automatically.";
            if (clipboard_notice_ == ClipboardNotice::Conflict)
                detail = "Changed elsewhere. Check the current setting before retrying.";
            if (clipboard_notice_ == ClipboardNotice::SaveFailed)
                detail = "Save not confirmed. Check the current setting before retrying.";
            return {tr(clipboard_state_.enabled ? "History enabled" : "History disabled"), tr(detail)};
        });
        enable_history_ = button("Enable history");
        disable_history_ = button("Disable history");
        enable_history_->on_click.connect([this] { refresh_clipboard(true); });
        disable_history_->on_click.connect([this] { refresh_clipboard(false); });
        privacy_card_->add_full_widget(dir_actions({enable_history_, disable_history_}), 38);
        privacy_card_->add_row("Copied text", "Disabling history clears unpinned entries and stops collection.", nullptr);
        privacy_card_->add_row("Pinned snippets", "Pins are stored separately. Normal copying still works.", nullptr);
        page->add_card(privacy_card_);
        pages_.push_back(page);
        show_clipboard();
    }

    void build_desktop_tab() {
        desktop_tab_ = static_cast<int>(pages_.size());
        auto page = std::make_shared<TabPage>("DesktopPage");

        auto panel_card = std::make_shared<SectionCard>("Floating Bottom Taskbar", "Configure taskbar alignment and panel height");
        taskbar_align_seg_->on_selected.connect([this](int idx) {
            pending_app_.taskbar_align = idx == 1 ? "left" : "center";
            mark_dirty();
        });
        panel_card->add_row("Taskbar Alignment", "Center icons like Windows 11 / Plasma or align left", taskbar_align_seg_);

        panel_height_slider_->set_range(34.0f, 64.0f);
        panel_height_slider_->on_value_changed.connect([this](float v) {
            if (syncing_appearance_) return;
            pending_app_.panel_height = static_cast<int>(v + 0.5f);
            mark_dirty();
        });
        panel_card->add_row("Taskbar Height", "Adjust floating bottom panel height (34px – 64px)", panel_height_slider_);
        page->add_card(panel_card);
        page->add_card(shortcut_card());
        page->add_card(rule_card());

        auto pins_card = std::make_shared<SectionCard>("Pinned Taskbar Applications", "Top to bottom sets the left-to-right order for this account.");
        pinned_list_->on_selected.connect([this](int i) { update_pin_actions(i); });
        up_btn_->on_click.connect([this] { move_pin(-1); });
        down_btn_->on_click.connect([this] { move_pin(1); });
        unpin_btn_->on_click.connect([this] {
            int i = pinned_list_->selected();
            if (i < 0 || i >= static_cast<int>(pin_ids_.size())) return;
            auto ids = pin_ids_;
            ids.erase(ids.begin() + i);
            edit_pins(ids, i);
        });
        auto actions = std::make_shared<Widget>();
        auto layout = std::make_shared<HBoxLayout>();
        layout->set_spacing(ui_px(8));
        for (auto button : {up_btn_, down_btn_, unpin_btn_}) layout->add_widget(button, 1);
        actions->set_layout(layout);
        pins_card->add_full_widget(pinned_list_, 180);
        pins_card->add_full_widget(actions, 36);
        page->add_card(pins_card);

        auto catalog = std::make_shared<SectionCard>("Available Applications");
        pin_search_->on_text_changed.connect([this](const std::string &) { filter_catalog(); });
        pin_btn_->on_click.connect([this] { pin_selected(); });
        auto refresh = button("Refresh");
        refresh->on_click.connect([this] { refresh_catalog(); });
        catalog->add_full_widget(pin_search_, 36);
        catalog->add_full_widget(available_list_, 180);
        catalog->add_full_widget(pin_btn_, 36);
        catalog->add_row("Application catalog", "Rescan installed applications", refresh);
        page->add_card(catalog);

        auto wm_card = std::make_shared<SectionCard>("Window Frames & Borders", "Customize rounded corners and window outlines");
        radius_seg_->set_options({"0px", "4px", "8px", "12px", "16px"});
        radius_seg_->on_selected.connect([this](int idx) {
            static constexpr int radii[] = {0, 4, 8, 12, 16};
            pending_app_.window_radius = radii[std::clamp(idx, 0, 4)];
            mark_dirty();
        });
        wm_card->add_row("Window Radius", "Corner rounding for floating windows", radius_seg_);

        border_seg_->set_options({"0px", "1px", "2px", "3px"});
        border_seg_->on_selected.connect([this](int idx) {
            pending_app_.border_width = std::clamp(idx, 0, 3);
            mark_dirty();
        });
        wm_card->add_row("Border Width", "Outline thickness around window frames", border_seg_);
        page->add_card(wm_card);

        pages_.push_back(page);
    }

    static std::string mode_label(const DisplayMode &m) {
        std::string label = m.name + "   " + std::to_string(m.width) + " x " + std::to_string(m.height);
        if (m.millihertz) {
            label += "   " + std::to_string(m.millihertz / 1000) + "." +
                     std::to_string(1000 + m.millihertz % 1000).substr(1) + " Hz";
        }
        return label;
    }

    static bool same_mode(const DisplayMode &m, const DisplayMode &requested) {
        return m.key == requested.key && m.output == requested.output && m.crtc == requested.crtc &&
               m.monitor_id == requested.monitor_id && m.topology_id == requested.topology_id &&
               m.outputs == requested.outputs && m.origin == requested.origin && m.rotation == requested.rotation &&
               m.framebuffer == requested.framebuffer;
    }

    bool preview_matches() const {
        auto modes = X11Backend::instance().display_modes();
        if (trial_routes_.empty()) return false;
        for (const auto &route : trial_routes_) {
            if (std::none_of(modes.begin(), modes.end(), [&](const auto &m) {
                // The combined framebuffer is recomputed after each CRTC change.
                auto target = route.target;
                target.framebuffer = m.framebuffer;
                return m.current && same_mode(m, target);
            })) return false;
        }
        return true;
    }

    bool restore_trial() {
        if (!preview_matches()) return false;
        auto &backend = X11Backend::instance();
        bool restored = true;
        for (auto it = trial_routes_.rbegin(); it != trial_routes_.rend(); ++it) {
            if (it->target.current) continue;
            auto modes = backend.display_modes();
            auto old = std::find_if(modes.begin(), modes.end(), [&](const auto &m) {
                auto previous = it->current;
                previous.framebuffer = m.framebuffer;
                return same_mode(m, previous);
            });
            DisplayMode ignored;
            if (old == modes.end() || !backend.change_mode(*old, ignored)) restored = false;
        }
        return restored && backend.restore_mode(previous_mode_);
    }

    using RecoveryStatus = SzpontDesktop::DisplayRecoveryStatus;
    SzpontDesktop::LayoutApproval approval_{};
    bool confirming_layout_{};
    std::shared_ptr<SectionCard> display_recovery_card_;
    std::shared_ptr<Button> confirm_layout_;

    static RecoveryStatus recovery_state() {
        auto &backend = X11Backend::instance();
        auto *d = backend.display();
        RecoveryStatus state{};
        if (!RecoveryStatus::read(d, backend.root_window(), XInternAtom(d, RecoveryStatus::name, False), state) ||
            !state.current(backend)) return {};
        return state;
    }

    static std::string live_mode(const DisplayMode &mode) {
        return mode_label(mode) + " @ " + std::to_string(mode.origin.x) + "," + std::to_string(mode.origin.y);
    }

    void refresh_display_recovery() {
        if (!display_recovery_card_ || confirming_layout_) return;
        approval_ = {};
        approval_.reviewed = recovery_state();
        const auto &state = approval_.reviewed;
        bool visible = state.safe;
        bool relayout = visible || display_recovery_card_->is_visible();
        display_recovery_card_->set_visible(visible);
        if (visible) {
            bool ready = state.layout && !state.busy && state.layout == RecoveryStatus::fingerprint(modes_);
            SzpontDesktop::DisplayProfile profile;
            bool captured = ready && profile.capture() == DisplayReply::Kept;
            std::vector<StorageRow> rows;
            for (auto &mode : modes_) {
                if (!mode.current) continue;
                std::string missing;
                auto saved = captured ? profile.preferred(modes_, mode, &missing) : nullptr;
                auto value = !captured ? tr("Unavailable") : saved ? mode_label(*saved) :
                    missing.empty() ? tr("No matching display profile") : missing + " · " + tr("Unavailable");
                rows.push_back({tr("Current") + " · " + live_mode(mode), tr("Saved (inactive)") + " · " + value});
            }
            if (captured && profile.unchanged()) {
                approval_.directory = profile.directory();
                approval_.profile = profile.version();
            } else rows.push_back({"Display recovery", ready ? "Cannot read display profile." : "Waiting for a stable layout…"});
            display_recovery_card_->replace_storage(rows);
            confirm_layout_->set_enabled(approval_.directory.filesystem && !pending_mode_ && mode_key_.empty());
        }
        if (relayout && active_tab_ == display_tab_ && size_t(display_tab_) < pages_.size())
            scroll_->set_content_height(pages_[display_tab_]->layout_cards(scroll_->viewport_width()));
    }

    void confirm_layout() {
        if (saving_ || pending_mode_ || transaction_ || !mode_key_.empty() || !approval_.directory.filesystem ||
            recovering() || keyboard_trial_ || mode_dialog_->is_visible()) return;
        auto &backend = X11Backend::instance();
        auto *owner = static_cast<X11WindowData *>(window_.backend_handle());
        auto state = recovery_state();
        if (!owner || !state.safe || state.busy || state.sequence != approval_.reviewed.sequence ||
            state.layout != RecoveryStatus::fingerprint(backend.display_modes())) {
            refresh_modes();
            return set_status(tr("Layout not confirmed. Review the current displays."), true);
        }
        if (!serial_ && getentropy(&serial_, sizeof(serial_))) serial_ = 0;
        if (!++serial_) ++serial_;
        approval_.serial = serial_;
        confirming_layout_ = pending_mode_ = true;
        decision_ = Decision::Keep;
        save_error_.clear();
        mode_wait_->set_visible(true);
        window_.set_focused_widget(nullptr);
        window_.set_focus_scope(mode_wait_.get());
        set_status(tr("Waiting for display confirmation…"));
        XEvent event{};
        auto &msg = event.xclient;
        msg.type = ClientMessage;
        msg.window = backend.root_window();
        msg.message_type = XInternAtom(backend.display(), RecoveryStatus::confirm, False);
        msg.format = 32;
        msg.data.l[0] = owner->x_win;
        msg.data.l[1] = serial_;
        msg.data.l[2] = state.sequence;
        msg.data.l[3] = uint32_t(state.session);
        msg.data.l[4] = state.session >> 32;
        XChangeProperty(backend.display(), owner->x_win, msg.message_type, msg.message_type, 8, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(&approval_), sizeof(approval_));
        if (!XSendEvent(backend.display(), msg.window, False, SubstructureRedirectMask, &event))
            return display_reply(serial_, DisplayReply::Rejected);
        XFlush(backend.display());
        watch_mode(5000);
    }

    void refresh_modes() {
        modes_ = X11Backend::instance().display_modes();
        refresh_display_recovery();
        std::vector<ListEntry> entries;
        int selected = -1;
        for (auto &m : modes_) {
            if (mode_key_.empty() ? (m.current && selected < 0) :
                (m.key == mode_key_ && (!imported_screen_ || m.monitor_id == imported_screen_->target.monitor_id)))
                selected = entries.size();
            auto label = mode_label(m);
            if (m.current) label += tr("   (current)");
            entries.push_back({label, {}, {}});
        }
        if (entries.empty()) entries.push_back({tr("No active RandR modes available"), {}, {}});
        mode_list_->set_entries(std::move(entries));
        mode_list_->set_selected(selected, false);
        mode_apply_->set_enabled(!pending_mode_ && selected >= 0 && !mode_key_.empty());
    }

    void cancel_preview() {
        preview_ = false;
        decision_ = Decision::Cancel;
        mode_dialog_->dismiss();
        window_.set_focus_scope(mode_wait_.get());
        if (transaction_) transaction_->resume(Phase::Undoing);
        X11Backend::instance().decide_mode(window_.backend_handle(), serial_, false);
    }

    bool trial_current() const {
        return pending_mode_ && decision_ == Decision::Pending && preview_matches() &&
               std::chrono::steady_clock::now() < preview_deadline_;
    }

    void decide_display(bool keep) {
        if (!preview_) return;
        preview_ = false;
        if (!keep || !trial_current()) return cancel_preview();
        if (!transaction_ || transaction_->phase != Phase::Preview || transaction_serial_ != serial_)
            return cancel_preview();
        set_status(tr("Saving settings… Close to cancel."));
        transaction_->resume(Phase::Writing);
    }

    void display_reply(unsigned serial, DisplayReply result) {
        if (!pending_mode_ || serial != serial_) return;
        if (result == DisplayReply::Preview) {
            if (preview_ || decision_ != Decision::Pending ||
                !transaction_ || transaction_->phase != Phase::Preview) return;
            Application::instance()->cancel_timer(mode_response_timer_);
            watch_mode(18000);
            preview_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(15);
            preview_ = true;
            if (!preview_matches()) return decide_display(false);
            std::string summary;
            for (auto &route : trial_routes_) summary += (summary.empty() ? "" : " · ") + mode_label(route.target);
            mode_dialog_->present(tr("Keep this display mode?"), summary + tr("\nReverts automatically after 15 seconds."),
                                  tr("Keep changes"), [this] { decide_display(true); });
            return;
        }
        Application::instance()->cancel_timer(mode_response_timer_);
        if (group_trial_ && !confirming_layout_) {
            auto &backend = X11Backend::instance();
            auto *owner = static_cast<X11WindowData *>(window_.backend_handle());
            if (owner) XDeleteProperty(backend.display(), owner->x_win,
                XInternAtom(backend.display(), SzpontDesktop::DisplayGroupRequest::property, False));
        }
        pending_mode_ = preview_ = false;
        mode_dialog_->dismiss();
        mode_wait_->set_visible(saving_);
        window_.set_focus_scope(saving_ ? mode_wait_.get() : nullptr);
        bool repair = confirming_layout_;
        if (repair) {
            confirming_layout_ = false;
            auto &backend = X11Backend::instance();
            auto *owner = static_cast<X11WindowData *>(window_.backend_handle());
            if (owner) XDeleteProperty(backend.display(), owner->x_win, XInternAtom(backend.display(), RecoveryStatus::confirm, False));
            auto state = recovery_state();
            if (result == DisplayReply::Kept && (!owner || state.safe || state.busy || !state.sequence ||
                state.session != approval_.reviewed.session || state.owner != approval_.reviewed.owner ||
                state.layout != approval_.reviewed.layout || state.layout != RecoveryStatus::fingerprint(backend.display_modes())))
                result = DisplayReply::Rejected;
        }
        bool kept = result == DisplayReply::Kept && decision_ == Decision::Keep && save_error_.empty();
        refresh_modes();
        update(header_rect_);
        if (kept) {
            if (transaction_ && transaction_serial_ == serial && transaction_->phase == Phase::Published) {
                transaction_->mode_kept = true;
                transaction_->resume(Phase::Committing);
            } else set_status(tr(repair ? "Layout saved. Automatic display selection restored." : "Display saved."));
            return;
        }
        const char *message = repair ? "Layout not confirmed. Review the current displays." : "Mode unavailable or preview expired.";
        switch (result) {
            case DisplayReply::Reverted: message = "Display restored."; break;
            case DisplayReply::SaveFailed: message = "Cannot save display profile."; break;
            case DisplayReply::RestoreFailed: message = "Cannot restore mode."; break;
            case DisplayReply::ProfileConflict: message = "Conflict: display profile changed elsewhere."; break;
            case DisplayReply::SyncUncertain: message = "Display sync failed. Persistence uncertain."; break;
            case DisplayReply::RollbackFailed: message = "Cannot undo display profile. Check settings."; break;
            default: break;
        }
        if (transaction_) {
            if (save_error_.empty() || result != DisplayReply::Reverted) save_error_ = tr(message);
            transaction_->resume(Phase::Undoing);
            set_status(tr("Restoring settings…"));
        } else set_status(tr(message), result != DisplayReply::Reverted);
    }

    void watch_mode(int milliseconds) {
        mode_response_timer_ = Application::instance()->set_timeout(milliseconds, [this, serial = serial_] {
            if (!pending_mode_ || serial_ != serial) return;
            if (!confirming_layout_) X11Backend::instance().decide_mode(window_.backend_handle(), serial, false);
            display_reply(serial, DisplayReply::Rejected);
        });
    }

    void start_preview() {
        if (pending_mode_ || mode_dialog_->is_visible()) return;
        refresh_modes();
        if (group_trial_ && (!imported_screen_ || !imported_screen_->available(modes_) || !window_.backend_handle())) return;
        if (std::none_of(modes_.begin(), modes_.end(), [this](const auto &mode) {
                return mode.current && same_mode(mode, previous_mode_);
            })) return;
        auto target = std::find_if(modes_.begin(), modes_.end(), [this](const auto &mode) {
            return same_mode(mode, selected_mode_);
        });
        if (target == modes_.end()) {
            set_status(tr("Selected display mode unavailable. Select another or revert."), true);
            return;
        }
        pending_mode_ = true;
        decision_ = Decision::Pending;
        save_error_.clear();
        if (picker_ && picker_->is_visible()) picker_->close();
        // Keep the form frozen even between dismissal and the final WM reply.
        mode_wait_->set_visible(true);
        window_.set_focused_widget(nullptr);
        window_.set_focus_scope(mode_wait_.get());
        set_status(tr("Waiting for display confirmation…"));
        mode_apply_->set_enabled(false);
        // The mode list is replaced on RandR events. Bind the decision to the
        // original selection, even if the server reassigns mode IDs on resize.
        requested_ = *target;
        if (!serial_ && getentropy(&serial_, sizeof(serial_))) serial_ = 0;
        if (!++serial_) ++serial_;
        transaction_serial_ = serial_;
        auto &backend = X11Backend::instance();
        auto message = requested_;
        if (group_trial_) {
            SzpontDesktop::DisplayGroupRequest group{};
            group.serial = serial_;
            group.fingerprint = RecoveryStatus::fingerprint(modes_);
            for (auto &route : trial_routes_) {
                auto m = std::find_if(modes_.begin(), modes_.end(), [&](auto &item) { return same_mode(item, route.target); });
                group.selections[group.count++] = {uint32_t(m->output), uint32_t(m->mode)};
            }
            auto atom = XInternAtom(backend.display(), group.property, False);
            auto *owner = static_cast<X11WindowData *>(window_.backend_handle());
            XChangeProperty(backend.display(), owner->x_win, atom, atom, 8, PropModeReplace,
                            reinterpret_cast<const unsigned char *>(&group), sizeof(group));
            message.output = group.marker;
        }
        backend.request_mode(window_.backend_handle(), serial_, message);
        watch_mode(5000);
    }

    void build_display_tab() {
        display_tab_ = static_cast<int>(pages_.size());
        auto page = std::make_shared<TabPage>("DisplayPage");
        auto &backend = X11Backend::instance();

        display_recovery_card_ = std::make_shared<SectionCard>("Display recovery", "Safe login paused automatic display selection.");
        confirm_layout_ = button("Save current layout");
        confirm_layout_->on_click.connect([this] { confirm_layout(); });
        display_recovery_card_->add_row("Resume automatic selection", "Use the active modes at login", confirm_layout_);
        page->add_card(display_recovery_card_);

        auto disp_card = std::make_shared<SectionCard>("Display & Graphics Pipeline", "Active X11 and DRM/KMS hardware status");
        disp_card->add_full_widget(mode_list_, 136);
        disp_card->add_row("Resolution", "15-second preview", mode_apply_);
        backend.on_display_change = [this] {
            refresh_modes();
            if (backup_screen_ && !saving_ && !pending_mode_) {
                include_screen_->set_checked(false, false);
                preview_preset();
            }
        };
        backend.on_display_reply = [this](unsigned serial, DisplayReply result) { display_reply(serial, result); };
        mode_list_->on_selected.connect([this](int i) {
            if (saving_ || pending_mode_ || i < 0 || size_t(i) >= modes_.size()) return;
            auto selection = screen_selection(modes_[i]);
            if (!modes_[i].current && !selection) {
                refresh_modes();
                return set_status(tr("Cannot save display profile."), true);
            }
            imported_screen_ = std::move(selection);
            mode_key_ = imported_screen_ ? imported_screen_->target.key : std::string{};
            mode_apply_->set_enabled(!mode_key_.empty());
            confirm_layout_->set_enabled(mode_key_.empty() && approval_.directory.filesystem);
            mark_dirty(false);
        });
        mode_apply_->on_click.connect([this] { apply_sections(Screen, false); });
        refresh_modes();
        disp_card->add_row("Graphics Driver", snapshot_.gpu_driver, nullptr);
        disp_card->add_row("MIT-SHM Presentation", backend.has_shm() ? "Active (Zero-Copy)" : "Standard XPutImage", nullptr);
        disp_card->set_status_badge(3, backend.has_shm() ? "ACTIVE" : "FALLBACK", backend.has_shm());
        if (!backend.server_vendor().empty()) {
            disp_card->add_row("X11 Server", backend.server_vendor(), nullptr);
        }
        page->add_card(disp_card);

        auto power_card = std::make_shared<SectionCard>("Turn off screen when idle",
            "Apply to save for this account. Move the mouse or press a key to wake the screen.");
        power_timeout_->on_selected.connect([this](int i) {
            if (i < 0 || size_t(i) >= std::size(session_dpms_minutes)) return;
            pending_region_.dpms_minutes = session_dpms_minutes[i];
            schedule_draft();
            update(header_rect_);
        });
        power_card->add_full_widget(power_timeout_, 36);
        page->add_card(power_card);

        auto input_card = input_card_ = std::make_shared<SectionCard>("Keyboard & Pointer", "Apply to update X11 and save for this account");
        kbd_repeat_switch_->on_toggled.connect([this](bool on) {
            pending_region_.input.repeat = on;
            schedule_draft();
            update(header_rect_);
        });
        input_card->add_row("Keyboard Auto-Repeat", "Repeat held keys automatically in X11", kbd_repeat_switch_);
        input_card->add_row("Repeat Delay", delay_label(pending_region_.input), delay_slider_);
        input_card->add_row("Repeat Rate", rate_label(pending_region_.input), rate_slider_);
        delay_slider_->on_value_changed.connect([this](float v) {
            pending_region_.input.delay_ms = static_cast<int>(v + 0.5f);
            schedule_draft();
            input_card_->set_detail(delay_slider_.get(), delay_label(pending_region_.input));
            update(header_rect_);
        });
        rate_slider_->on_value_changed.connect([this](float v) {
            pending_region_.input.rate_hz = static_cast<int>(v + 0.5f);
            schedule_draft();
            input_card_->set_detail(rate_slider_.get(), rate_label(pending_region_.input));
            update(header_rect_);
        });

        ptr_accel_slider_->on_value_changed.connect([this](float v) {
            int value = static_cast<int>(v + 0.5f);
            if (value == pending_region_.input.acceleration) return;
            pending_region_.input.acceleration = value;
            schedule_draft();
            set_status(tr("Pointer acceleration: ") + std::to_string(value) + tr("x. Click Apply to save."));
            update(header_rect_);
        });
        input_card->add_row("Pointer Speed", "Mouse acceleration multiplier (1x – 8x)", ptr_accel_slider_);

        ptr_thresh_slider_->on_value_changed.connect([this](float v) {
            int value = static_cast<int>(v + 0.5f);
            if (value == pending_region_.input.threshold) return;
            pending_region_.input.threshold = value;
            schedule_draft();
            set_status(tr("Pointer threshold: ") + std::to_string(value) + tr(" px. Click Apply to save."));
            update(header_rect_);
        });
        input_card->add_row("Acceleration Threshold", "Movement distance before acceleration kicks in", ptr_thresh_slider_);
        page->add_card(input_card);

        auto login_card = std::make_shared<SectionCard>("Display Manager (/etc/szpontlogin.conf)",
                                                        geteuid() == 0 ? "Sign-in screen policy (Administrator)"
                                                                       : "Read-only preview (root required to edit /etc)");
        login_title_box_->set_enabled(geteuid() == 0);
        login_title_box_->on_text_changed.connect([this](const std::string &) { login_dirty_ = true; mark_dirty(false); });
        login_card->add_row("Greeter Heading", "Title shown on the graphical login card", login_title_box_);

        login_user_box_->set_enabled(geteuid() == 0);
        login_user_box_->on_text_changed.connect([this](const std::string &) { login_dirty_ = true; mark_dirty(false); });
        login_card->add_row("Default Username", "Pre-selected user account on sign-in", login_user_box_);

        login_root_switch_->set_enabled(geteuid() == 0);
        login_root_switch_->on_toggled.connect([this](bool) { login_dirty_ = true; mark_dirty(false); });
        login_card->add_row("Allow Root Sign-In", "Show root account in graphical greeter", login_root_switch_);
        page->add_card(login_card);

        pages_.push_back(page);
    }

    void build_network_tab() {
        network_tab_ = static_cast<int>(pages_.size());
        auto page = std::make_shared<TabPage>("NetworkPage");

        auto if_card = std::make_shared<SectionCard>("Network Interfaces", "Active kernel network interfaces via getifaddrs()");
        if (snapshot_.interfaces.empty()) {
            if_card->add_row("No Interfaces", "Kernel reported no active IPv4 interfaces", nullptr);
        } else {
            for (size_t i = 0; i < snapshot_.interfaces.size(); ++i) {
                const auto &iface = snapshot_.interfaces[i];
                if_card->add_dynamic_row([iface] {
                    return std::make_pair(iface.name + (iface.loopback ? tr(" (Loopback)") : " (Ethernet)"),
                                          "IP " + iface.ip + tr("  ·  Mask ") + iface.netmask);
                });
                if_card->set_status_badge(static_cast<int>(i), iface.up ? "UP" : "DOWN", iface.up);
            }
        }
        page->add_card(if_card);

        bool is_root = geteuid() == 0;
        auto host_card = std::make_shared<SectionCard>("Hostname & DNS Resolvers",
                                                       is_root ? "System identity and /etc/resolv.conf"
                                                               : "Read-only preview (root required to edit /etc)");
        hostname_box_->set_enabled(is_root);
        hostname_box_->on_text_changed.connect([this](const std::string &) { sys_dirty_ = true; mark_dirty(false); });
        host_card->add_row("System Hostname", "/etc/hostname", hostname_box_);

        dns1_box_->set_enabled(is_root);
        dns1_box_->on_text_changed.connect([this](const std::string &) { sys_dirty_ = true; mark_dirty(false); });
        host_card->add_row("Primary DNS", "Preferred nameserver in /etc/resolv.conf", dns1_box_);

        dns2_box_->set_enabled(is_root);
        dns2_box_->on_text_changed.connect([this](const std::string &) { sys_dirty_ = true; mark_dirty(false); });
        host_card->add_row("Secondary DNS", "Fallback nameserver in /etc/resolv.conf", dns2_box_);
        page->add_card(host_card);

        auto svc_card = std::make_shared<SectionCard>("Boot Services (/etc/rc.conf)", "Manage daemons started at boot and inspect running state");
        svc_net_switch_->set_enabled(is_root);
        svc_net_switch_->on_toggled.connect([this](bool) { sys_dirty_ = true; mark_dirty(false); });
        svc_card->add_row("Network Initialization (network_enable)", "Bring up lo and eth0 during boot", svc_net_switch_);

        svc_sshd_switch_->set_enabled(is_root);
        svc_sshd_switch_->on_toggled.connect([this](bool) { sys_dirty_ = true; mark_dirty(false); });
        svc_card->add_row("OpenSSH Server (sshd_enable)",
                          snapshot_.sshd_running ? "Current state: Running" : "Current state: Stopped",
                          svc_sshd_switch_);

        svc_httpd_switch_->set_enabled(is_root);
        svc_httpd_switch_->on_toggled.connect([this](bool) { sys_dirty_ = true; mark_dirty(false); });
        svc_card->add_row("HTTP Daemon (httpd_enable)",
                          snapshot_.httpd_running ? "Current state: Running" : "Current state: Stopped",
                          svc_httpd_switch_);
        page->add_card(svc_card);

        pages_.push_back(page);
    }

    void build_system_tab() {
        system_tab_ = static_cast<int>(pages_.size());
        auto page = std::make_shared<TabPage>("SystemPage");

        auto about_card = std::make_shared<SectionCard>("SzpontOS Operating System",
                                                        "(C) Copyright by Szpont Industries. All rights reserved.");
        about_card->add_dynamic_row([this] {
            return std::make_pair(tr("Edition"), snapshot_.os_name + "  ·  v" + snapshot_.os_version +
                (snapshot_.build_id.empty() ? "" : tr(" (Build ") + snapshot_.build_id + ")"));
        });
        about_card->add_row("Kernel & Arch", snapshot_.kernel, nullptr);
        about_card->add_row("Processor", snapshot_.cpu_model + " (" + std::to_string(snapshot_.cpu_cores) + " vCPU)", nullptr);

        uptime_label_ = std::make_shared<Label>(format_uptime(snapshot_.uptime_sec));
        uptime_label_->set_text_alignment(TextAlignment::Right);
        uptime_label_->set_font(current_theme().default_font());
        about_card->add_row("System Uptime", "Time elapsed since boot", uptime_label_);
        page->add_card(about_card);

        save_card_ = std::make_shared<SectionCard>("Write diagnostics", "Folder permissions only. No test files are created.");
        storage_refresh_ = button("Refresh");
        storage_open_ = button("Open folder");
        storage_move_ = button("Move…");
        auto folders = button("User Folders");
        storage_refresh_->on_click.connect([this] { request_storage(); });
        storage_open_->on_click.connect([this] {
            auto row = selected_location();
            if (!row || row->open_path.empty()) return;
            if (!row->target.matches(probe_storage(row->open_path))) {
                request_storage();
                return set_status(tr("Folder changed. Refreshing…"), true);
            }
            auto pid = spawn_detached("/usr/bin/szponter", row->open_path.c_str());
            if (pid > 0) trial_children_.push_back(pid);
            else set_status(tr("Cannot start Szponter"), true);
        });
        folders->on_click.connect([this] { select_tab(dirs_tab_); });
        storage_move_->on_click.connect([this] {
            auto row = selected_location();
            if (!row || row->folder < 0) return;
            select_tab(dirs_tab_);
            if (active_tab_ != dirs_tab_) return;
            if (expand_dir(dir_boxes_[row->folder]->text()) != row->path ||
                !row->probe.matches(probe_storage(row->path)))
                return set_status(tr("Folder profile changed. Check status and reload folders."), true);
            browse_folder(row->folder, true);
        });
        save_list_->on_selected.connect([this](int) { show_location(); });
        bool running = storage_worker_.fd() >= 0;
        if (running) Application::instance()->watch_fd(storage_worker_.fd(), [this] { storage_ready(); });
        storage_refresh_->set_enabled(running);
        storage_open_->set_enabled(false);
        storage_move_->set_enabled(false);
        save_list_->set_entries({{tr(running ? "Checking folders…" : "Cannot start settings worker. Retry Apply."), {}, {}}});
        save_card_->add_full_widget(save_list_, 164);
        save_card_->add_full_widget(dir_actions({storage_refresh_, storage_open_}), 36);
        save_card_->add_full_widget(dir_actions({folders, storage_move_}), 36);
        page->add_card(save_card_);

        auto mem_card = memory_card_ = std::make_shared<SectionCard>("Memory & Storage", "Live kernel memory and mounted filesystems");
        mem_bar_ = std::make_shared<ProgressBar>(
            snapshot_.mem_total_kb > 0
                ? static_cast<float>(snapshot_.mem_used_kb) / static_cast<float>(snapshot_.mem_total_kb)
                : 0.0f);
        mem_card->add_full_widget(mem_bar_, 14);
        mem_label_ = std::make_shared<Label>(
            format_kb(snapshot_.mem_used_kb) + tr(" used of ") + format_kb(snapshot_.mem_total_kb) +
            "  (" + format_kb(snapshot_.mem_free_kb) + tr(" free)"),
            current_theme().caption_font(), current_theme().text_secondary());
        mem_card->add_full_widget(mem_label_, 22);
        page->add_card(mem_card);

        auto tools_card = std::make_shared<SectionCard>("System Tools", "Launch companion diagnostics and utilities");
        auto mon_btn = button("Open Monitor");
        mon_btn->on_click.connect([]() { spawn_detached("/usr/bin/szpontmon"); });
        tools_card->add_row("System Monitor", "Inspect live CPU load and running processes", mon_btn);
        page->add_card(tools_card);

        pages_.push_back(page);
    }

    int dirs_tab_{-1};
    LatestWorker<DirectoryRequest> dir_worker_;
    uint64_t dir_request_{};
    bool dirs_loading_{};
    DirDefaults dir_defaults_;
    std::array<std::shared_ptr<TextBox>, DirCount> dir_boxes_;
    std::shared_ptr<TabPage> dirs_page_, browser_page_;
    std::shared_ptr<ListBox> browser_list_{std::make_shared<ListBox>()};
    std::shared_ptr<Label> browser_path_{std::make_shared<Label>()};
    std::shared_ptr<Button> use_dir_;
    int browse_index_{-1};
    file_version_t browse_identity_{};
    std::string browse_path_;
    std::vector<std::string> browse_children_;
    std::string dirs_path_, selector_path_, selector_base_;

    using MoveAction = SettingsFolders::Action;
    LatestWorker<SettingsFolders::Request> migration_worker_;
    SettingsFolders::Report migration_;
    uint64_t migration_id_{};
    bool migration_busy_{}, migration_reserved_{}, moving_folder_{}, migration_reload_{};
    const char *migration_message_{};
    std::shared_ptr<SectionCard> move_name_card_;
    std::shared_ptr<TextBox> move_name_{std::make_shared<TextBox>()};
    std::shared_ptr<ListBox> move_changes_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> move_confirm_, move_undo_, move_check_;

    std::string move_assignment(const SettingsFolders::Change &change) const {
        std::string title = change.key;
        for (int i = 0; i < DirCount; ++i) if (change.key == dir_names[i])
            title = tr(field_names[DocumentsDir + i]) + " (" + change.key + ")";
        if (auto primary = migration_.primary(); primary && change.key != primary->key)
            title += " • " + tr(change.from == primary->from ? "Alias" : "Nested folder");
        return title;
    }

    const char *move_phase() const {
        return migration_.state == "preview" ? "Review folder move" : migration_.state == "prepared" ? "Move prepared" :
               migration_.state == "moved" ? "Files moved; profile pending" : "Profile saved; finish cleanup";
    }

    void show_migration() {
        auto &phase = migration_.state;
        bool preview = phase == "preview";
        bool ready = !migration_busy_ && !dirs_loading_ && config_base_[DirsFile].readable && !dirs_dirty();
        for (auto &box : dir_boxes_) box->set_enabled(!dirs_loading_ && config_base_[DirsFile].readable && !migration_.pending());
        move_confirm_->set_text(tr(preview ? "Move folder" : "Resume move"));
        move_confirm_->set_enabled(ready && (preview || migration_.pending()));
        move_undo_->set_text(tr(preview ? "Cancel preview" : "Undo move"));
        move_undo_->set_enabled(!migration_busy_ && (preview || (ready && migration_.can_rollback())));
        move_check_->set_enabled(!migration_busy_ && !migration_reload_);
        std::vector<ListEntry> rows;
        if (migration_message_) rows.push_back({tr(migration_message_), {}, {}});
        if (!migration_busy_ && (preview || migration_.pending())) {
            rows.push_back({tr(move_phase()), migration_.key + " • " + std::to_string(migration_.changes.size()), {}});
            for (const auto &change : migration_.changes) {
                if (change.from.size() <= 36 && change.to.size() <= 36) {
                    rows.push_back({move_assignment(change), change.from, {}});
                    rows.push_back({"→ " + change.to, {}, {}});
                    continue;
                }
                rows.push_back({move_assignment(change), {}, {}});
                for (const auto *path : {&change.from, &change.to}) {
                    for (size_t pos = 0; pos < path->size();) {
                        auto end = std::min(pos + 36, path->size());
                        while (end < path->size() && ((*path)[end] & 0xc0) == 0x80 && end > pos) --end;
                        if (end == pos) ++end;
                        rows.push_back({(pos ? "    " : path == &change.from ? "− " : "→ ") + path->substr(pos, end - pos), {}, {}});
                        pos = end;
                    }
                }
            }
        }
        move_changes_->set_entries(std::move(rows));
    }

    void discard_move_preview() {
        if (migration_.state != "preview") return;
        migration_ = {};
        migration_.state = "idle";
        migration_message_ = "No unfinished folder move.";
        show_migration();
    }

    void run_migration(MoveAction action, std::string name = {}, std::string target = {}) {
        if (migration_busy_ || migration_reload_ || saving_ || pending_mode_ || mode_dialog_->is_visible()) return;
        if (migration_worker_.fd() < 0) {
            migration_message_ = SettingsFolders::failed;
            show_migration();
            return set_status(tr(migration_message_), true);
        }
        if (action != MoveAction::Status) {
            if (dirs_loading_ || !config_base_[DirsFile].readable) return set_status(tr("Cannot read folder settings"), true);
            if (dirs_dirty()) return set_status(tr("Apply or revert folder edits first."), true);
            if (recovering()) {
                if (!migration_.pending() || (action != MoveAction::Resume && action != MoveAction::Rollback)) return;
            } else if (!flush_draft()) return;
            // Reserve the folder form until the worker hands it back. Other
            // panels remain editable while the helper checks or moves files.
            migration_reserved_ = true;
            dirs_loading_ = true;
        }
        migration_busy_ = true;
        migration_message_ = action == MoveAction::Status || action == MoveAction::Preview ?
            "Checking folder move…" : "Updating folders…";
        show_migration();
        migration_worker_.submit({++migration_id_, action, std::move(name), std::move(target), migration_.raw,
            dirs_path_, selector_path_, selector_base_, ProfileIO::profile_directory(), XdgRegistry::defaults_path(),
            config_base_[DirsFile].version, migration_.identity});
    }

    void migration_ready() {
        auto result = migration_worker_.take();
        if (!result.id || result.id != migration_id_) return;
        migration_busy_ = false;
        migration_ = std::move(result.report);
        migration_message_ = result.error ? result.error : result.completed ? "Folder operation complete." :
            migration_.state == "idle" ? "No unfinished folder move." : nullptr;
        if (result.error) set_status(tr(result.error), true);
        else if (result.id == 1 && migration_.state != "idle") {
            if (!recovering() && active_tab_ == 0 && !mode_dialog_->is_visible()) select_tab(dirs_tab_);
            set_status(tr("Unfinished move. Open User Folders."), true);
        }
        if (result.reload || (migration_reserved_ && migration_.state == "committed" && result.error)) {
            migration_reload_ = true;
            dirs_loading_ = false;
            reload_dirs();
        } else if (migration_reserved_) {
            dirs_loading_ = false;
        }
        migration_reserved_ = false;
        show_migration();
        if (recovering() && !dirs_loading_ && !catalog_pending_) select_tab(review_tab_);
    }

    void confirm_migration(bool undo) {
        if (migration_busy_ || saving_ || dirs_loading_ || mode_dialog_->is_visible()) return;
        bool preview = migration_.state == "preview";
        auto action = undo ? MoveAction::Rollback : preview ? MoveAction::Move : MoveAction::Resume;
        if (undo ? !migration_.can_rollback() : !preview && !migration_.pending()) return;
        if (auto primary = migration_.primary()) {
            auto change = *primary;
            auto label = tr(undo ? "Undo move" : preview ? "Move folder" : "Resume move");
            auto summary = tr("Affected assignments: ") + std::to_string(migration_.changes.size());
            mode_dialog_->present(label + " • " + change.key, summary + "\n" + (undo ? change.from : change.to), label,
                [this, action, change, plan = migration_.raw] {
                    if (plan != migration_.raw) return set_status(tr(SettingsFolders::conflict), true);
                    run_migration(action, change.key, change.to);
                });
        }
    }

    bool dirs_dirty() const {
        for (int key = DocumentsDir; key < FieldCount; ++key) {
            const auto &box = dir_boxes_[key - DocumentsDir];
            if (box && box->text() != config_base_[DirsFile].displayed(key)) return true;
        }
        return false;
    }

    void reload_dirs() {
        if (dirs_loading_ || saving_) return;
        if (browse_index_ >= 0) select_tab(dirs_tab_);
        if (dir_worker_.fd() < 0) {
            set_status(tr("Cannot start settings worker. Retry Apply."), true);
            return;
        }
        dirs_loading_ = true;
        show_migration();
        dir_worker_.submit({++dir_request_, dirs_path_, selector_path_});
    }

    void directory_ready() {
        auto result = dir_worker_.take();
        if (!result.id || result.id != dir_request_) return;
        if (dirs_loading_) {
            dirs_loading_ = false;
            bool reverting = config_base_[DirsFile].readable;
            // A deferred paste may arrive after the form was reserved. Keep
            // its original merge base so Apply can detect concurrent edits.
            if (migration_reload_ && dirs_dirty()) {
                set_status(tr(SettingsFolders::conflict), true);
            } else if (result.ok) {
                discard_move_preview();
                dir_defaults_ = std::move(result.defaults);
                config_base_[DirsFile] = std::move(result.profile);
                selector_base_ = std::move(result.selector_data);
                sync_configs(DirsFile, DirsFile);
                if (portable_ && backup_dirs_) preview_preset();
                if (migration_reload_) {
                    if (!recovering()) refresh_review();
                    set_status(tr(migration_message_), migration_.state != "idle");
                } else if (reverting) set_status(tr("Changes reverted."));
                update(header_rect_);
            } else set_status(tr("Cannot load ") + dirs_path_ + tr(". Retry Revert."), true);
            if (migration_reload_ && !result.ok && !dirs_dirty()) config_base_[DirsFile].readable = false;
            migration_reload_ = false;
            show_migration();
            if (recovering()) select_tab(review_tab_);
            else if (reverting && result.ok) flush_draft();
            return;
        }
        if (browse_index_ < 0) return;
        if (!result.ok) {
            browser_path_->set_text(tr("Cannot load ") + result.path);
            browse_path_ = std::move(result.path);
            return;
        }
        browse_path_ = std::move(result.path);
        browse_identity_ = result.identity;
        browse_children_ = std::move(result.children);
        std::vector<ListEntry> entries;
        for (const auto &path : browse_children_)
            entries.push_back({path.substr(path.rfind('/') + 1), {}, "folder"});
        browser_list_->set_entries(std::move(entries));
        browser_list_->set_selected(-1);
        browser_path_->set_text(tr(field_names[DocumentsDir + browse_index_]) + ": " + browse_path_);
        use_dir_->set_enabled((moving_folder_ || browse_path_ != "/") && (active_tab_ != presets_tab_ ||
                              (browse_identity_.filesystem && browse_path_ != expand_dir("$HOME/"))));
    }

    void open_dir(std::string path) {
        if (browse_index_ < 0 || saving_) return;
        use_dir_->set_enabled(false);
        browse_children_.clear();
        browser_list_->set_entries({});
        browser_path_->set_text(tr("Loading folders…"));
        dir_worker_.submit({++dir_request_, std::move(path), {}});
    }

    void browse_folder(int i, bool moving = false) {
        if (saving_ || dirs_loading_ || !config_base_[DirsFile].readable || dir_worker_.fd() < 0) return;
        if (migration_.pending()) return set_status(tr("Check folder move status first."), true);
        if (moving && dirs_dirty()) return set_status(tr("Apply or revert folder edits first."), true);
        if (moving && (migration_busy_ || (migration_.state != "idle" && migration_.state != "preview")))
            return set_status(tr("Check folder move status first."), true);
        moving_folder_ = moving;
        move_name_card_->set_visible(moving);
        use_dir_->set_text(tr(moving ? "Preview move" : "Use this folder"));
        if (moving) {
            auto source = expand_dir(dir_boxes_[i]->text());
            move_name_->set_text(source.substr(source.rfind('/') + 1));
        }
        browse_index_ = i;
        scroll_->set_content(browser_page_);
        scroll_->set_content_height(browser_page_->layout_cards(scroll_->viewport_width()));
        browse_path_ = expand_dir("$HOME/");
        open_dir(browse_path_);
    }

    static std::shared_ptr<Widget> dir_actions(std::initializer_list<std::shared_ptr<Button>> buttons) {
        auto actions = std::make_shared<Widget>();
        auto layout = std::make_shared<HBoxLayout>();
        layout->set_spacing(ui_px(8));
        for (auto &control : buttons) layout->add_widget(control, 1);
        actions->set_layout(layout);
        return actions;
    }

    void build_dir_browser() {
        browser_page_ = std::make_shared<TabPage>("DirectoryBrowser");
        auto card = std::make_shared<SectionCard>("Choose folder");
        move_name_card_ = std::make_shared<SectionCard>("Move folder", "Open the destination parent and enter a new folder name.");
        move_name_card_->add_row("New folder name", "", move_name_);
        browser_page_->add_card(move_name_card_);
        auto up = button("Parent folder"), open = button("Open folder"), cancel = button("Cancel");
        use_dir_ = button("Use this folder");
        up->on_click.connect([this] {
            open_dir(browse_path_.substr(0, std::max<size_t>(1, browse_path_.rfind('/'))));
        });
        auto enter = [this](int i) {
            if (i >= 0 && size_t(i) < browse_children_.size()) open_dir(browse_children_[i]);
        };
        browser_list_->on_activated.connect(enter);
        open->on_click.connect([this, enter] { enter(browser_list_->selected()); });
        cancel->on_click.connect([this] { select_tab(active_tab_); });
        use_dir_->on_click.connect([this] {
            if (saving_ || browse_index_ < 0) return;
            if (moving_folder_) {
                auto leaf = move_name_->text();
                if (leaf.empty() || leaf == "." || leaf == ".." || leaf.find_first_of("/\t\n\r") != leaf.npos)
                    return set_status(tr("Enter a single folder name."), true);
                auto target = (browse_path_ == "/" ? "/" : browse_path_ + "/") + leaf;
                if (target.size() >= 256) return set_status(tr("Folder path is too long."), true);
                auto index = browse_index_;
                select_tab(dirs_tab_);
                run_migration(MoveAction::Preview, dir_names[index], target);
                return;
            }
            auto path = home_location(browse_path_);
            if (active_tab_ == presets_tab_) {
                FolderTarget target{path, browse_identity_};
                if (!backup_dirs_ || path == "$HOME/" || !target.matches()) return set_status(tr(folder_error), true);
                auto &row = folder_rows_[browse_index_];
                row.target = std::move(target);
                row.selected = false;
                select_tab(presets_tab_);
                return;
            }
            dir_boxes_[browse_index_]->set_text(path);
            mark_dirty(false);
            select_tab(dirs_tab_);
        });
        card->add_full_widget(browser_path_, 26);
        card->add_full_widget(browser_list_, 180);
        card->add_full_widget(dir_actions({up, open}), 36);
        card->add_full_widget(dir_actions({cancel, use_dir_}), 36);
        browser_page_->add_card(card);
    }

    void build_dirs_tab() {
        dirs_tab_ = static_cast<int>(pages_.size());
        dirs_page_ = std::make_shared<TabPage>("UserFoldersPage");
        build_dir_browser();
        auto moves = std::make_shared<SectionCard>("Move folder", "Move all contents and update every listed assignment immediately.");
        move_confirm_ = button("Resume move");
        move_undo_ = button("Undo move");
        move_check_ = button("Check status");
        move_confirm_->on_click.connect([this] { confirm_migration(false); });
        move_undo_->on_click.connect([this] {
            if (migration_.state == "preview") discard_move_preview();
            else confirm_migration(true);
        });
        move_check_->on_click.connect([this] { run_migration(MoveAction::Status); });
        moves->add_full_widget(move_changes_, 190);
        moves->add_full_widget(dir_actions({move_check_, move_undo_, move_confirm_}), 36);
        dirs_page_->add_card(moves);
        auto card = std::make_shared<SectionCard>("User Folders", "Changing a location does not move existing files.");
        for (int key = DocumentsDir; key < FieldCount; ++key) {
            int i = key - DocumentsDir;
            auto &box = dir_boxes_[i];
            box = std::make_shared<TextBox>();
            box->set_enabled(false);
            box->on_text_changed.connect([this](const std::string &) {
                dirs_page_->update();
                mark_dirty(false);
            });
            card->add_dynamic_row([key, box] {
                const auto &path = box->text();
                bool disabled = path == "$HOME/" || path == "${HOME}/";
                return std::make_pair(tr(field_names[key]), tr(disabled ? "Location disabled" : "Absolute path or $HOME/…"));
            }, box);
            auto browse = button("Reassign…"), reset = button("Default"), disable = button("Disable"), move = button("Move…");
            browse->on_click.connect([this, i] { browse_folder(i); });
            move->on_click.connect([this, i] { browse_folder(i, true); });
            auto set = [this, i](const std::string &path) {
                if (saving_ || dirs_loading_ || migration_.pending() || !config_base_[DirsFile].readable) return;
                dir_boxes_[i]->set_text(path);
                dirs_page_->update();
                mark_dirty(false);
            };
            reset->on_click.connect([this, set, i] { set(dir_defaults_[i]); });
            disable->on_click.connect([set] { set("$HOME/"); });
            card->add_full_widget(dir_actions({browse, move, reset, disable}), 36);
        }
        dirs_page_->add_card(card);
        pages_.push_back(dirs_page_);
        if (dir_worker_.fd() >= 0) Application::instance()->watch_fd(dir_worker_.fd(), [this] { directory_ready(); });
        reload_dirs();
        if (migration_worker_.fd() >= 0)
            Application::instance()->watch_fd(migration_worker_.fd(), [this] { migration_ready(); });
        if (!wallpaper_only_) run_migration(MoveAction::Status);
    }

    using CatalogView = SettingsCatalog::View;
    struct CatalogRequest : SettingsCatalog::Request {
        std::vector<std::string> compare_defaults;
        bool session_view{};
        std::unique_ptr<Trial::Request> trial{};
        struct Result : SettingsCatalog::Request::Result {
            XdgRegistry::Choices effective;
            std::unique_ptr<Trial::Batch> trial{};
        };
        Result run() {
            if (trial) {
                Result result{};
                result.id = id;
                result.trial = std::make_unique<Trial::Batch>(trial->run());
                return result;
            }
            Result result{SettingsCatalog::Request::run(), {}};
            // An absent local key can still mask a changed inherited handler.
            // Resolve it against the same per-type version used for Apply.
            for (const auto &mime : compare_defaults) {
                if (result.error) break;
                auto it = result.data.versions.find(mime);
                std::string stored;
                if (it == result.data.versions.end() ||
                    (!session_view && (!it->second.stored_default(stored) || !stored.empty()))) continue;
                XdgRegistry::Version current;
                auto app = XdgRegistry::read_only_default(mime, current, result.error);
                if (!result.error && !current.same_association(it->second)) result.error = EAGAIN;
                if (!result.error) result.effective[mime] = app.id;
            }
            return result;
        }
    };
    using CatalogWorker = LatestWorker<CatalogRequest>;
    std::unique_ptr<CatalogWorker> catalog_worker_;
    uint64_t catalog_generation_{};
    CatalogView catalog_view_{};
    bool catalog_pending_{}, catalog_closed_{}, catalog_discard_{};
    bool startup_valid_{};
    std::string catalog_error_, catalog_environment_, displayed_mime_;
    XdgRegistry::Versions app_versions_;
    XdgRegistry::Choices inherited_base_, interrupted_defaults_;
    std::vector<SzpontDesktop::XdgApp> handlers_;

    void invalidate_catalog() {
        if (trial_launching_ && !catalog_closed_) return;
        if (trial_pending_) {
            trial_pending_ = false;
            show_trial();
        }
        ++catalog_generation_;
        catalog_pending_ = catalog_discard_ = false;
        if (catalog_worker_) catalog_worker_->cancel_pending();
    }

    void shutdown_catalog() {
        if (catalog_closed_) return;
        catalog_closed_ = true;
        invalidate_catalog();
        if (!catalog_worker_) return;
        if (auto app = Application::instance()) app->unwatch_fd(catalog_worker_->fd());
        catalog_worker_->stop();
    }

    void clear_catalog_error() {
        if (!catalog_error_.empty() && status_ == catalog_error_) set_status({});
        catalog_error_.clear();
    }

    void catalog_failed(int error) {
        if (active_tab_ == effective_tab_) show_effective(nullptr, true);
        catalog_error_ = tr("Read failed: ") + tr(strerror(error)) + tr(". Try again.");
        if (catalog_view_ == CatalogView::Apps && displayed_mime_.empty())
            current_app_->set_text(catalog_error_);
        if (catalog_view_ == CatalogView::Startup && startup_entries_.empty())
            startup_source_->set_text(catalog_error_);
        if (catalog_view_ == CatalogView::Startup && !repair_.id.empty()) {
            startup_valid_ = false;
            show_startup();
            repair_note_->set_text(catalog_error_);
        }
        set_status(catalog_error_, true);
    }

    void refresh_catalog(bool discard = false, bool defaults = false, bool overview = false) {
        if (catalog_closed_ || saving_ || transaction_ || trial_launching_) return;
        if (trial_pending_) invalidate_catalog();
        CatalogView view;
        if (recovering()) {
            if (dirs_loading_) return;
            if (!draft_apps_read_ && (interrupted_.count("emulator") || has_prefix("mime:"))) view = CatalogView::Apps;
            else if (!draft_startup_read_ && has_prefix("start:")) view = CatalogView::Startup;
            else return;
            overview = true;
        } else if (defaults) view = CatalogView::Defaults;
        else if (active_tab_ == effective_tab_) { view = CatalogView::Apps; overview = true; }
        else if (active_tab_ == apps_tab_) view = CatalogView::Apps;
        else if (active_tab_ == startup_tab_) view = CatalogView::Startup;
        else if (active_tab_ == desktop_tab_) view = CatalogView::Menu;
        else return;
        if (view == CatalogView::Apps && discard && mime_types_->selected_indices().empty())
            return set_status(tr("Select at least one type."), true);
        auto account = SettingsCatalog::environment();
        auto mime = view == CatalogView::Apps ? selected_mime() : std::string{};
        if (active_tab_ != effective_tab_ && account != catalog_environment_) {
            invalidate_catalog();
            clear_trial();
            catalog_environment_ = account;
            app_versions_.clear();
            issues_.clear();
            displayed_mime_.clear();
            startup_valid_ = false;
            startup_switch_->set_enabled(false);
            startup_order_->set_enabled(false);
            startup_delay_->set_enabled(false);
        }
        if (view == CatalogView::Apps && active_tab_ != effective_tab_ && displayed_mime_ != mime) {
            invalidate_catalog();
            displayed_mime_.clear();
            handlers_.clear();
            show_apps();
        }
        if (!overview && catalog_pending_ && view == catalog_view_ && discard == catalog_discard_) return;
        catalog_view_ = view;
        if (view == CatalogView::Startup && !repair_.id.empty() && !startup_valid_) show_startup();
        if (view == CatalogView::Startup && !startup_valid_ && startup_entries_.empty())
            startup_source_->set_text(tr("Loading applications…"));
        if (!catalog_worker_) {
            catalog_worker_ = std::make_unique<CatalogWorker>();
            if (catalog_worker_->fd() < 0) {
                catalog_worker_.reset();
                return catalog_failed(EAGAIN);
            }
            Application::instance()->watch_fd(catalog_worker_->fd(), [this] { catalog_ready(); });
        }
        catalog_pending_ = true;
        catalog_discard_ = discard;
        CatalogRequest request{{++catalog_generation_, generation_, view, mime, account, discard, false, {}, desktop_path_}, {}};
        if (view == CatalogView::Apps) {
            if (active_tab_ == effective_tab_) {
                request.session_view = true;
                request.compare_defaults = XdgRegistry::document_types();
            }
            if (recovering()) for (const auto &type : XdgRegistry::document_types()) {
                auto it = interrupted_.find("mime:" + type);
                if (it != interrupted_.end()) request.compare_defaults.push_back(type);
            }
            request.overview = overview || discard || app_versions_.empty();
            if (discard) {
                for (int i : mime_types_->selected_indices())
                    request.discard_types.push_back(XdgRegistry::document_types()[i]);
            }
        }
        catalog_worker_->submit(std::move(request));
    }

    void catalog_ready() {
        auto result = catalog_worker_->take();
        if (catalog_closed_ || !result.id || result.id != catalog_generation_) return;
        catalog_pending_ = catalog_discard_ = false;
        if (result.trial) return trial_ready(std::move(*result.trial));
        if (recovering()) {
            bool ok = !result.error && result.account == SettingsCatalog::environment();
            if (!ok) {
                catalog_failed(result.error ? result.error : EAGAIN);
                return;
            }
            if (result.view == CatalogView::Apps) {
                draft_apps_read_ = true;
                emulator_ready_ = result.data.emulator_readable;
                emulator_base_ = std::move(result.data.emulator);
                emulators_ = std::move(result.data.emulators);
                inherited_emulator_ = std::move(result.data.inherited);
                interrupted_defaults_ = std::move(result.effective);
                app_versions_ = std::move(result.data.versions);
                for (auto &issue : result.data.issues) issues_[issue.mime] = std::move(issue);
            } else {
                draft_startup_read_ = true;
                startup_valid_ = true;
                show_startup_list(&result.data.startup);
            }
            return select_tab(review_tab_);
        }
        if (saving_ || transaction_ || result.transaction != generation_ || pending_mode_ || mode_dialog_->is_visible()) return;
        if (result.account != SettingsCatalog::environment()) return refresh_catalog();
        if (result.error) return catalog_failed(result.error);
        clear_catalog_error();
        if (active_tab_ == effective_tab_) return show_effective(&result);
        if (result.view == CatalogView::Apps) {
            if (active_tab_ != apps_tab_ || result.mime != selected_mime()) return;
            emulator_ready_ = result.data.emulator_readable;
            if (!emulator_draft_) emulator_base_ = std::move(result.data.emulator);
            emulators_ = std::move(result.data.emulators);
            inherited_emulator_ = std::move(result.data.inherited);
            show_emulators();
            for (const auto &type : result.discard_types) discard_app(type);
            if (result.discard) set_status(tr("Selected types reloaded."));
            for (auto &[type, version] : result.data.versions) {
                app_versions_[type] = std::move(version);
                issues_.erase(type);
            }
            for (auto &issue : result.data.issues) issues_[issue.mime] = std::move(issue);
            displayed_mime_ = result.mime;
            handlers_ = std::move(result.data.apps);
            show_apps();
        } else if (result.view == CatalogView::Startup) {
            if (active_tab_ != startup_tab_) return;
            if (result.discard) {
                if (!repair_.id.empty()) {
                    startup_drafts_.erase(repair_.id);
                    imported_startup_.erase(repair_.id);
                    startup_choices_.erase(repair_.id);
                } else {
                    startup_drafts_.clear();
                    imported_startup_.clear();
                    startup_choices_.clear();
                }
                set_status(tr("Startup apps reloaded."));
            }
            auto &entries = result.data.startup;
            repair_stale_ = false;
            // Retain the opaque CAS token and program of every edited row,
            // including a row removed externally since the edit.
            for (const auto &base : startup_entries_) {
                if (!startup_drafts_.count(base.app.id)) continue;
                auto it = std::find_if(entries.begin(), entries.end(), [&](const auto &e) { return e.app.id == base.app.id; });
                if (base.app.id == repair_.id)
                    repair_stale_ = it == entries.end() || !same_startup(base, *it) || !base.same_profile(*it);
                if (it == entries.end()) entries.push_back(base);
                else *it = base;
            }
            startup_valid_ = true;
            show_startup_list(&entries);
        } else {
            catalog_ = std::move(result.data.apps);
            show_shortcut_apps();
            refresh_rules();
            if (result.view == CatalogView::Defaults) apply_appearance_defaults();
            else refresh_pins(pinned_list_->selected());
        }
        if (result.discard) { mark_dirty(false); flush_draft(); }
    }

    void add_catalog_refresh(const std::shared_ptr<SectionCard> &card) {
        auto refresh = button("Refresh");
        refresh->on_click.connect([this] { refresh_catalog(false, false, true); });
        card->add_full_widget(refresh, 36);
    }

    void build_startup_tab() {
        startup_tab_ = static_cast<int>(pages_.size());
        auto page = std::make_shared<TabPage>("StartupPage");
        auto card = std::make_shared<SectionCard>("At next sign-in", repair_.id.empty() ?
            "Reset restores the selected default. Reload discards all startup edits." :
            "Reset restores login defaults. Reload discards edits to this entry only.");
        startup_list_->on_selected.connect([this](int) { show_startup(); });
        startup_card_ = card;
        startup_switch_->on_toggled.connect([this](bool) { edit_startup(); });
        startup_order_->on_value_changed.connect([this](float) { edit_startup(); });
        startup_delay_->on_value_changed.connect([this](float) { edit_startup(); });
        if (!repair_.id.empty()) {
            card->add_full_widget(repair_report_, 26);
            card->add_full_widget(repair_note_, 26);
            card->add_full_widget(repair_command_, 26);
        }
        card->add_full_widget(startup_list_, repair_.id.empty() ? 214 : 60);
        auto actions = std::make_shared<Widget>();
        auto layout = std::make_shared<HBoxLayout>();
        layout->set_spacing(ui_px(8));
        startup_up_->on_click.connect([this] { move_startup(-1); });
        startup_down_->on_click.connect([this] { move_startup(1); });
        startup_defaults_->on_click.connect([this] {
            if (!startup_valid_ || saving_ || pending_mode_) return;
            for (const auto &entry : startup_entries_) {
                if (!entry.editable) continue;
                auto value = startup_value(entry);
                value.schedule = entry.default_schedule;
                stage_startup(entry, value);
            }
            show_startup_list();
            mark_dirty(false);
        });
        if (repair_.id.empty()) {
            for (auto button : {startup_up_, startup_down_, startup_defaults_}) layout->add_widget(button, 1);
        } else {
            auto review = button("Review changes");
            review->on_click.connect([this] { select_tab(review_tab_); });
            layout->add_widget(repair_reset_, 1);
            layout->add_widget(review, 1);
            repair_reset_->on_click.connect([this] { reset_startup(); });
        }
        actions->set_layout(layout);
        card->add_full_widget(actions, 36);
        card->add_full_widget(startup_source_, 26);
        card->add_full_widget(startup_state_, 26);
        card->add_row("Start at login", "Apply saves changes for this account", startup_switch_);
        card->add_row("Startup order", "", startup_order_);
        card->add_row("Minimum delay", "", startup_delay_);
        add_catalog_refresh(card);
        page->add_card(card);
        pages_.push_back(page);
    }

    const XdgRegistry::AutostartEntry *selected_startup() const {
        int i = startup_list_->selected();
        if (!repair_.id.empty()) return i == 0 && !repair_stale_ ? find_startup(startup_entries_, repair_.id) : nullptr;
        return i >= 0 && size_t(i) < startup_entries_.size() ? &startup_entries_[i] : nullptr;
    }

    static std::string startup_label(StartupPreference value) {
        return tr(value.enabled ? "On" : "Off") + " · #" + std::to_string(value.schedule.order) +
               " · " + std::to_string(value.schedule.delay) + " s";
    }

    // An unavailable command was skipped, not disabled. XDG permits writing
    // a Hidden mask in this case, but no schedule or command edits.
    static bool disable_only(const StartupRepair::Entry &entry) {
        return !entry.app.hidden && (entry.skip_reason == "TryExec unavailable" ||
                                     entry.skip_reason == "Invalid or unavailable Exec");
    }

    static StartupPreference startup_saved(const StartupRepair::Entry &entry) {
        return {entry.active() || disable_only(entry), entry.schedule};
    }

    void reset_startup() {
        if (auto entry = selected_startup(); entry && entry->editable)
            draft_startup({entry->default_enabled, entry->default_schedule});
    }

    StartupPreference startup_value(const XdgRegistry::AutostartEntry &entry) const {
        auto it = startup_drafts_.find(entry.app.id);
        return it == startup_drafts_.end() ? startup_saved(entry) : it->second;
    }

    void show_startup() {
        auto entry = selected_startup();
        bool ready = startup_valid_ && entry;
        bool editable = ready && entry->editable;
        startup_switch_->set_enabled(editable || (ready && disable_only(*entry)));
        repair_reset_->set_enabled(editable);
        if (!repair_.id.empty()) {
            repair_report_->set_text(tr("Login report: ") + (repair_.reason.empty() ? repair_.id + ".desktop" : repair_.reason));
            repair_command_->set_text(entry ? "Exec: " + startup_program(*entry).exec : "");
            std::string note;
            if (!startup_valid_) note = tr("Loading applications…") + " ";
            else if (repair_stale_) note = tr("Entry changed or removed. Review the draft or reload.") + " ";
            else if (auto reported = find_startup(startup_entries_, repair_.id)) {
                if (!repair_.snapshot.empty() && repair_.snapshot != StartupRepair::signature(*reported))
                    note = tr("Changed since login. Check the current entry: ");
                else note = tr("Reported entry: ");
            } else note = tr("Startup entry removed") + ": ";
            repair_note_->set_text(note + repair_.id + ".desktop");
        }
        startup_order_->set_enabled(editable);
        startup_delay_->set_enabled(editable);
        int index = startup_list_->selected();
        startup_up_->set_enabled(editable && index > 0);
        startup_down_->set_enabled(editable && size_t(index + 1) < startup_entries_.size());
        startup_defaults_->set_enabled(startup_valid_ && !startup_entries_.empty());
        auto value = entry ? startup_value(*entry) : StartupPreference{};
        syncing_startup_ = true;
        startup_order_->set_value(value.schedule.order);
        startup_delay_->set_value(value.schedule.delay);
        syncing_startup_ = false;
        startup_card_->set_detail(startup_order_.get(), std::to_string(value.schedule.order) + tr(" · Lower numbers run first"));
        startup_card_->set_detail(startup_delay_.get(), std::to_string(value.schedule.delay) + tr(" s · From start of login queue"));
        startup_source_->set_font(current_theme().caption_font());
        startup_source_->set_color(current_theme().text_secondary());
        startup_state_->set_color(current_theme().text_primary());
        if (!entry) {
            startup_source_->set_text(!repair_.id.empty() ? "" : startup_entries_.empty() ? tr("No startup applications found") : tr("Select an application"));
            startup_state_->set_text({});
            startup_switch_->set_checked(false, false);
            return;
        }
        startup_switch_->set_checked(value.enabled, false);
        startup_source_->set_text(entry->app.desktop_file);
        std::string state = entry->active() ? tr("Active") : tr(entry->skip_reason);
        if (disable_only(*entry)) state += tr(" · Can be disabled for this account");
        else if (!entry->editable) state += tr(" (read only)");
        if (!entry->system.desktop_file.empty()) state += tr("  •  Overrides ") + entry->system.desktop_file;
        startup_state_->set_text(state);
    }

    void show_startup_list(SettingsCatalog::Startup *loaded = nullptr) {
        auto current = selected_startup();
        std::string id = current ? current->app.id : repair_.id;
        if (loaded) startup_entries_ = std::move(*loaded);
        std::sort(startup_entries_.begin(), startup_entries_.end(), [this](const auto &a, const auto &b) {
            return SzpontDesktop::AutostartTimeline::earlier(startup_value(a).schedule, a.app.id,
                                                            startup_value(b).schedule, b.app.id);
        });
        std::vector<ListEntry> rows;
        int selected = startup_entries_.empty() || !id.empty() ? -1 : 0;
        for (const auto &entry : startup_entries_) {
            // Keep the complete catalog for recovery and the transaction,
            // but never substitute a neighbouring row in the repair view.
            if (!repair_.id.empty() && (entry.app.id != repair_.id || repair_stale_)) continue;
            if (entry.app.id == id) selected = static_cast<int>(rows.size());
            const auto &app = entry.app.name.empty() ? entry.system : entry.app;
            std::string detail = entry.user ? tr("User") : "System";
            if (!entry.system.desktop_file.empty()) detail += tr(" override");
            detail += "  •  " + (entry.active() ? tr("Active") : tr(entry.skip_reason));
            auto value = startup_value(entry);
            auto saved = startup_saved(entry);
            if (saved.enabled != value.enabled) detail += saved.enabled ? tr(" → Disable") : tr(" → Enable");
            detail = (saved != value ? "* #" : "#") + std::to_string(value.schedule.order) +
                     " · " + std::to_string(value.schedule.delay) + " s · " + detail;
            rows.push_back({app.name.empty() ? entry.app.id : app.name, detail + "  •  " + entry.app.id, app.icon});
        }
        startup_list_->set_entries(std::move(rows), true);
        startup_list_->set_selected(selected, false);
        show_startup();
    }

    void edit_startup() {
        if (syncing_startup_) return;
        draft_startup({startup_switch_->is_checked(), {int(startup_order_->value() + .5f), int(startup_delay_->value() + .5f)}});
    }

    void stage_startup(const XdgRegistry::AutostartEntry &entry, StartupPreference value) {
        if (value == startup_value(entry)) return;
        imported_startup_.erase(entry.app.id);
        startup_choices_.erase(entry.app.id);
        if (value == startup_saved(entry)) startup_drafts_.erase(entry.app.id);
        else startup_drafts_[entry.app.id] = value;
        if (catalog_discard_) invalidate_catalog();
    }

    void move_startup(int direction) {
        auto entry = selected_startup();
        int from = startup_list_->selected(), to = from + direction;
        if (!startup_valid_ || !entry || !entry->editable || saving_ || pending_mode_ ||
            to < 0 || size_t(to) >= startup_entries_.size()) return;
        std::vector<const XdgRegistry::AutostartEntry *> order;
        for (const auto &item : startup_entries_) order.push_back(&item);
        std::swap(order[from], order[to]);
        // Shift only the ranks that would break the requested order. If a
        // boundary or a read-only row blocks one direction, try the other.
        for (int step : {direction, -direction}) {
            std::vector<StartupPreference> values;
            for (auto item : order) values.push_back(startup_value(*item));
            bool possible = true;
            for (int i = step > 0 ? 1 : int(order.size()) - 2; i >= 0 && size_t(i) < order.size(); i += step) {
                int j = i - step;
                auto &rank = values[i].schedule.order;
                auto earlier = [&] {
                    int a = std::min(i, j), b = std::max(i, j);
                    return SzpontDesktop::AutostartTimeline::earlier(values[a].schedule, order[a]->app.id,
                                                                    values[b].schedule, order[b]->app.id);
                };
                if (earlier()) continue;
                rank = values[j].schedule.order;
                if (!earlier()) rank += step;
                if (!order[i]->editable || !values[i].schedule.valid()) { possible = false; break; }
            }
            if (!possible) continue;
            for (size_t i = 0; i < order.size(); ++i) stage_startup(*order[i], values[i]);
            show_startup_list();
            mark_dirty(false);
            return;
        }
        set_status(tr("Cannot move past a fixed startup position."), true);
    }

    void draft_startup(StartupPreference value) {
        auto entry = selected_startup();
        if (!startup_valid_ || !entry ||
            (!entry->editable && !(disable_only(*entry) && value.schedule == entry->schedule)) ||
            saving_ || pending_mode_ || !value.schedule.valid()) { show_startup(); return; }
        if (value == startup_value(*entry)) return;
        stage_startup(*entry, value);
        show_startup_list();
        mark_dirty(false);
    }

    void show_emulators() {
        if (trial_terminal_ != emulator_draft_) {
            trial_terminal_ = emulator_draft_;
            invalidate_trials({});
        }
        std::vector<ListEntry> rows;
        auto local = emulator_base_.records.empty() ? std::string{} : emulator_base_.records.back();
        auto choice = emulator_draft_.value_or(local);
        int selected = choice.empty() && (emulator_draft_ || emulator_base_.records.empty()) ? 0 : -1;
        rows.push_back({tr("System default"), emulators_.empty() ? tr("Unavailable") : inherited_emulator_, {}});
        for (const auto &path : emulators_) {
            auto name = path.substr(path.rfind('/') + 1);
            if (path == choice || choice == "/bin/" + name) selected = static_cast<int>(rows.size());
            rows.push_back({name == "szponterm" ? "Szponterm" : "xterm", path, name});
        }
        if (selected < 0) rows.front().detail = tr("Account choice") + ": " + tr("Unavailable") + " → " + rows.front().detail;
        if (!emulator_ready_) rows = {{tr("Cannot read szpontdesktop.conf."), {}, {}}};
        emulator_list_->set_entries(std::move(rows), true);
        emulator_list_->set_selected(emulator_ready_ ? selected : -1, false);
        emulator_list_->set_enabled(emulator_ready_);
        discard_emulator_->set_enabled(emulator_draft_.has_value());
    }

    void choose_emulator(int i) {
        if (saving_ || !emulator_ready_ || i < 0 || size_t(i) > emulators_.size()) return;
        imported_emulator_.reset();
        editing_emulator_ = true;
        std::string choice = i ? emulators_[i - 1] : "";
        const auto &records = emulator_base_.records;
        if (i ? (!records.empty() && records.back() == choice) : records.empty()) emulator_draft_.reset();
        else emulator_draft_ = choice;
        show_emulators();
        check_trial(false);
        mark_dirty(false);
    }

    void discard_emulator() {
        if (saving_) return;
        imported_emulator_.reset();
        emulator_draft_.reset();
        show_emulators();
        mark_dirty(false);
        refresh_catalog();
    }

    AssociationIssues issues_, repairs_;
    std::shared_ptr<ListBox> issue_list_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> inherit_app_{button("Restore inheritance for selected broken defaults")};
    std::shared_ptr<Button> review_repairs_{button("Preview repairs")};

    void show_issues() {
        std::vector<ListEntry> rows;
        int selected = -1;
        for (const auto &[mime, issue] : issues_) {
            if (mime == selected_mime() && mime_types_->selected_indices().size() == 1)
                selected = static_cast<int>(rows.size());
            auto title = mime + " • " + issue_reason(issue.issue);
            auto detail = stored_label(issue) + "  →  " + tr("Opens with: ") +
                (issue.effective.empty() ? tr("No compatible application installed") : issue.effective);
            if (repairs_.count(mime)) title = tr("Pending: ") + title;
            rows.push_back({title, detail, {}});
        }
        if (rows.empty()) rows.push_back({app_versions_.empty() ? tr("Loading applications…") :
                                         tr("No broken local defaults."), {}, {}});
        issue_list_->set_entries(std::move(rows), true);
        issue_list_->set_selected(selected, false);
        issue_list_->set_enabled(!issues_.empty());
        review_repairs_->set_enabled(!repairs_.empty());
    }

    std::unique_ptr<MimeHistory::Journal> mime_log_;
    std::optional<MimeHistory::Review> mime_review_;
    std::shared_ptr<ListBox> mime_operations_{std::make_shared<ListBox>()};
    std::shared_ptr<ListBox> mime_rows_{std::make_shared<ListBox>()};
    std::vector<std::string> mime_keys_;
    std::map<std::string, std::string> mime_blocked_;
    size_t mime_operation_{};

    void show_mime_operation(int index) {
        mime_review_.reset();
        mime_keys_.clear();
        mime_blocked_.clear();
        mime_rows_->set_entries({});
        mime_rows_->set_selected(-1, false);
        if (!mime_log_ || index < 0 || size_t(index) >= mime_log_->operations.size()) return;
        mime_operation_ = mime_log_->operations.size() - 1 - index;
        const auto &op = mime_log_->operations[mime_operation_];
        auto &review = mime_review_.emplace(*mime_log_);
        auto label = [](const std::string &id) { return id.empty() ? tr("Inherited") : id + ".desktop"; };
        std::vector<ListEntry> entries;
        for (const auto &[mime, row] : op.rows) {
            mime_keys_.push_back(mime);
            using E = MimeHistory::Eligibility;
            std::string reason;
            switch (review.inspect(op.id, mime, row, true)) {
            case E::Undone: reason = tr("Already restored"); break;
            case E::Uncertain: reason = tr("Uncertain publication"); break;
            case E::Later: reason = tr("Later change #") + std::to_string(review.latest.at(mime)); break;
            case E::Changed: reason = tr("Changed elsewhere"); break;
            case E::Malformed: reason = tr("Multiple or invalid defaults"); break;
            case E::Unavailable: reason = tr("Previous application unavailable"); break;
            case E::ReadError: reason = tr("Cannot verify association"); break;
            case E::Ready: break;
            }
            if (!reason.empty()) mime_blocked_[mime] = reason;
            auto title = mime + " • " + (reason.empty() ? tr("Can restore") : reason);
            auto before = row.malformed ? tr("Multiple or invalid defaults") : label(row.before);
            std::string current;
            const auto &version = review.versions.at(mime);
            auto now = review.error ? tr("Unavailable") : MimeHistory::local_choice(version, current)
                ? label(current) : tr("Multiple or invalid defaults");
            if (!review.error && !version.has_local_default()) {
                const auto &app = review.effective.at(mime);
                now += " (" + (app.empty() ? tr("Unavailable") : app) + ")";
            }
            entries.push_back({title, before + " → " + label(row.after) + " • " + tr("Now: ") + now, {}});
        }
        mime_rows_->set_entries(std::move(entries));
        mime_rows_->set_selected(-1, false);
    }

    void load_mime_history() {
        mime_log_ = std::make_unique<MimeHistory::Journal>();
        std::vector<ListEntry> entries;
        if (mime_log_->read_history()) {
            mime_log_.reset();
            entries.push_back({tr("Cannot read association history."), {}, {}});
        } else {
            for (auto it = mime_log_->operations.rbegin(); it != mime_log_->operations.rend(); ++it) {
                auto action = tr(it->action == "import" ? "Import" : it->action == "reset" ? "Restore inheritance" :
                                 it->action == "repair" ? "Repair" : "Default apps");
                entries.push_back({"#" + std::to_string(it->id) + " • " + action,
                                   it->rows.begin()->first + " • " + tr("MIME types: ") + std::to_string(it->rows.size()), {}});
            }
            if (entries.empty()) entries.push_back({tr("No association changes yet."), {}, {}});
        }
        bool available = mime_log_ && !mime_log_->operations.empty();
        mime_operations_->set_entries(std::move(entries));
        mime_operations_->set_enabled(available);
        mime_operations_->set_selected(available ? 0 : -1, false);
        show_mime_operation(available ? 0 : -1);
    }

    // A parent preference can affect every subtype and an open import preview.
    void reload_associations() {
        reviewed_handlers_.clear();
        if (active_tab_ == apps_tab_) load_mime_history();
        if (!mime_preview_.rows.empty()) {
            XdgRegistry::Choices choices;
            for (const auto &row : mime_preview_.rows) choices.emplace(row.mime, row.target);
            SettingsTransfer::Mime::Preview refreshed;
            if (refreshed.read(choices)) mime_preview_ = std::move(refreshed);
            else mime_preview_ = {};
        }
        app_versions_.clear();
        issues_.clear();
        displayed_mime_.clear();
        handlers_.clear();
        show_apps();
    }

    void restore_mime_history() {
        if (saving_ || transaction_ || trial_launching_ || recovering() || active_tab_ != apps_tab_) return;
        if (!mime_review_ || mime_rows_->selected_indices().empty()) return set_status(tr("Select at least one type."), true);
        auto &op = mime_log_->operations[mime_operation_];
        XdgRegistry::Choices changes;
        for (int i : mime_rows_->selected_indices()) {
            if (i < 0 || size_t(i) >= mime_keys_.size()) return;
            const auto &mime = mime_keys_[i];
            if (mime_blocked_.count(mime)) return set_status(mime + ": " + mime_blocked_.at(mime), true);
            if (app_drafts_.count(mime)) return set_status(mime + ": " + tr("Apply or discard the pending edit first."), true);
            changes.emplace(mime, op.rows.at(mime).before);
        }
        for (const auto &[mime, value] : changes) op.rows.at(mime).state = MimeHistory::Journal::Removing;
        // Keep both the history revision and the handler/profile tokens from the preview.
        int error;
        auto result = mime_log_->update(changes, mime_review_->versions, error);
        invalidate_catalog();
        reload_associations();
        refresh_catalog(false, false, true);
        using S = XdgRegistry::UpdateStatus;
        if (result.status == S::Published) return set_status(tr("Selected associations restored."));
        if (result.status == S::PublishedUnsynced)
            return set_status(tr("Associations restored. Synchronization not confirmed."), true);
        if (result.status == S::Indeterminate)
            return set_status(tr("Association publication uncertain. Refresh before retrying."), true);
        if (result.status == S::Conflict || result.error == EAGAIN || result.error == ENOENT)
            return set_status(tr("Association or application changed. Review the refreshed history."), true);
        set_status(tr("Cannot restore associations.") + " " + tr(strerror(result.error)), true);
    }

    Trial::Batch trials_;
    uint64_t trial_revision_{};
    std::optional<std::string> trial_terminal_;
    bool trial_pending_{}, trial_launching_{};
    std::vector<pid_t> trial_children_;
    std::map<std::string, SzpontDesktop::XdgApp> selected_handlers_;
    // MIME keys pin imported choices; absolute paths pin individual launched samples.
    std::map<std::string, Trial::Approval> tested_handlers_;
    std::shared_ptr<TrialList> trial_samples_{std::make_shared<TrialList>()};
    std::shared_ptr<ListBox> trial_details_{std::make_shared<ListBox>()};
    std::shared_ptr<Label> trial_status_{std::make_shared<Label>()};
    std::shared_ptr<Button> trial_open_{button("Open selected samples")};
    std::shared_ptr<Button> trial_retry_{button("Recheck selected samples")};
    std::shared_ptr<Button> trial_review_{button("Review changes")};
    std::shared_ptr<Button> trial_cancel_{button("Clear trial")};

    static std::string trial_text(std::string value) {
        for (auto &c : value) if (static_cast<unsigned char>(c) < 32 || c == 127) c = '?';
        return value;
    }

    void invalidate_trials(const std::string &mime) {
        if (trials_.empty()) return;
        if (trial_pending_ && !trial_launching_) invalidate_catalog();
        for (auto &r : trials_) {
            if (mime.empty() ? !r.app.terminal : (r.mime != mime && r.source != mime)) continue;
            tested_handlers_.erase(r.file.path);
            r.reset(++trial_revision_);
        }
        show_trial();
    }

    void validate_trials() {
        for (auto &r : trials_) {
            if (!r.pid && !r.ready()) continue;
            if (auto problem = r.stale(emulator_draft_)) {
                tested_handlers_.erase(r.file.path);
                r.pid = 0;
                r.problem = problem;
            }
        }
    }

    void show_trial_selection() {
        int index = trial_samples_->selected();
        bool chosen = index >= 0 && size_t(index) < trials_.size();
        const Trial::Review empty{};
        const auto &r = chosen ? trials_[index] : empty;
        const auto &marks = trial_samples_->selected_indices();
        bool ready = std::any_of(marks.begin(), marks.end(), [this](int i) { return trials_[i].ready(); });
        trial_open_->set_enabled(!trial_pending_ && ready);
        trial_retry_->set_enabled(!trial_pending_ && !marks.empty());
        trial_review_->set_enabled(!trial_pending_ && std::any_of(trials_.begin(), trials_.end(),
            [](const auto &sample) { return sample.pid > 0; }));
        trial_cancel_->set_enabled(!trials_.empty() && !trial_launching_);
        std::vector<ListEntry> rows;
        if (chosen) rows.push_back({r.mime.empty() ? tr("Sample") : r.mime, trial_text(r.file.path), {}});
        if (r.version.valid()) {
            rows.push_back({tr("Current: ") + (r.current.id.empty() ? tr("No compatible application installed") :
                            trial_text(r.current.name)), r.current.id, r.current.icon});
            auto next = r.app.id.empty() ? r.proposed : r.app.name;
            auto detail = r.proposed;
            if (!r.source.empty() && r.source != r.mime) detail += "  •  " + r.source;
            if (!r.terminal.empty()) detail += "  •  " + r.terminal;
            rows.push_back({tr("Proposed: ") + (next.empty() ? "—" : trial_text(next)), trial_text(detail), r.app.icon});
        }
        trial_details_->set_entries(std::move(rows));
        auto message = tr(trial_launching_ ? "Checking and launching…" : trial_pending_ ? "Checking document…" :
            r.problem ? r.problem : r.pid > 0 ? "Launched. Review changes to save the association." :
            r.ready() ? "Ready to open the original document." : chosen ? "Recheck selected samples" : "Choose a sample for a pending app choice.");
        if (r.error) message += " " + tr(strerror(r.error));
        trial_status_->set_text(message);
        trial_status_->set_font(current_theme().caption_font());
        trial_status_->set_color(r.problem ? current_theme().danger() : r.pid > 0 ? current_theme().success() : current_theme().text_primary());
    }

    void show_trial() {
        std::stable_sort(trials_.begin(), trials_.end(), [](const auto &a, const auto &b) {
            return std::tie(a.mime, a.source) < std::tie(b.mime, b.source);
        });
        std::vector<ListEntry> rows;
        for (const auto &r : trials_) {
            auto group = r.mime.empty() ? tr("Sample") : r.mime;
            if (!r.source.empty() && r.source != r.mime) group += " ← " + r.source;
            auto name = r.file.path.substr(r.file.path.rfind('/') + 1);
            auto title = std::string(r.problem ? "! " : r.pid ? "✓ " : "") + trial_text(name);
            auto detail = group + "  ·  " + (r.current.id.empty() ? "—" : r.current.id) + " → " +
                          (r.proposed.empty() ? "—" : r.proposed);
            rows.push_back({title, trial_text(detail), r.app.icon});
        }
        trial_samples_->refresh(std::move(rows), trials_);
        show_trial_selection();
    }

    void clear_trial() {
        if (trial_launching_) return;
        if (trial_pending_) invalidate_catalog();
        for (const auto &r : trials_) tested_handlers_.erase(r.file.path);
        trials_.clear();
        show_trial();
    }

    void trial_ready(Trial::Batch results) {
        trial_pending_ = false;
        if (trial_launching_) {
            trial_launching_ = false;
            mode_wait_->set_visible(false);
            window_.set_focus_scope(nullptr);
        }
        std::map<uint64_t, Trial::Review *> pending;
        for (auto &r : trials_) pending.emplace(r.revision, &r);
        for (auto &result : results) {
            if (result.pid > 0) trial_children_.push_back(result.pid);
            auto it = pending.find(result.revision);
            if (it == pending.end() || it->second->file.path != result.file.path) continue;
            if (result.pid > 0) tested_handlers_[result.file.path] = result.approval();
            *it->second = std::move(result);
        }
        validate_trials();
        show_trial();
    }

    void check_trial(bool launch, bool retry = false) {
        if (saving_ || transaction_ || trial_pending_ || active_tab_ != apps_tab_ || recovering()) return;
        Trial::Batch samples;
        for (size_t i = 0; i < trials_.size(); ++i) {
            auto &r = trials_[i];
            if ((launch || retry) && !trial_samples_->selected_indices().count(int(i))) continue;
            if (launch && !r.ready()) continue;
            if (retry) {
                tested_handlers_.erase(r.file.path);
                r.reset(++trial_revision_);
            } else if (!launch && (r.problem || r.version.valid())) continue;
            samples.push_back(r);
        }
        if (samples.empty()) return;
        if (!catalog_worker_ || catalog_discard_) return set_status(tr("Refresh applications and try again."), true);
        // Serialize probes with the catalog scan. The save worker already
        // drains this worker before publishing any account environment changes.
        invalidate_catalog();
        CatalogRequest job{};
        job.id = ++catalog_generation_;
        job.trial = std::make_unique<Trial::Request>(Trial::Request{
            std::move(samples), app_drafts_, app_base_, selected_handlers_, emulator_draft_, launch});
        trial_pending_ = catalog_pending_ = true;
        trial_launching_ = launch;
        if (launch) {
            mode_wait_->set_visible(true);
            window_.set_focused_widget(nullptr);
            window_.set_focus_scope(mode_wait_.get());
        }
        show_trial();
        catalog_worker_->submit(std::move(job));
    }

    void pick_trial(bool folder) {
        if (saving_ || transaction_ || trial_launching_ || active_tab_ != apps_tab_ || recovering() ||
            (picker_ && picker_->is_visible())) return;
        picker_ = std::make_shared<FilePicker>(tr(folder ? "Choose folder" : "Choose documents"), false, "", &window_);
        auto accept = [this, folder, picker = picker_.get()](const std::vector<FilePicker::OpenFile> &files) {
            if (picker != picker_.get() || active_tab_ != apps_tab_ || saving_ || transaction_ || trial_launching_) return;
            if (trial_pending_) invalidate_catalog();
            auto account = SettingsCatalog::environment();
            for (const auto &file : files) {
                if (file.path.empty()) continue;
                auto it = std::find_if(trials_.begin(), trials_.end(), [&](const auto &r) { return r.file.path == file.path; });
                if (it == trials_.end()) it = trials_.emplace(trials_.end());
                tested_handlers_.erase(file.path);
                *it = {};
                it->file = {file.path, file.version, file.parent};
                it->folder = folder;
                it->account = account;
                it->revision = ++trial_revision_;
            }
            check_trial(false);
        };
        if (folder) {
            picker_->choose_directory().connect([accept](const std::string &path, file_version_t version) {
                accept({{path, version, {}}});
            });
        } else {
            // on_path alone loses the file and parent tokens approved by the picker.
            picker_->set_multiple(true);
            picker_->on_paths.connect(accept);
        }
        picker_->show();
    }

    void build_trial(const std::shared_ptr<TabPage> &page) {
        auto card = std::make_shared<SectionCard>("Test an app association", "Ctrl/Shift: select samples. Opening them does not save settings.");
        auto file = button("Choose documents"), folder = button("Choose folder");
        trial_samples_->set_multiple(true);
        trial_samples_->on_selected.connect([this](int) { show_trial_selection(); });
        trial_retry_->on_click.connect([this] { check_trial(false, true); });
        file->on_click.connect([this] { pick_trial(false); });
        folder->on_click.connect([this] { pick_trial(true); });
        trial_cancel_->on_click.connect([this] { clear_trial(); });
        trial_open_->on_click.connect([this] { check_trial(true); });
        trial_review_->on_click.connect([this] {
            if (saving_ || trial_pending_) return;
            validate_trials();
            unsigned sections = 0;
            for (const auto &r : trials_) if (r.pid > 0) {
                sections |= repairs_.count(r.source) ? Repairs : Apps;
                if (r.source != r.mime && app_drafts_.count(r.mime))
                    sections |= repairs_.count(r.mime) ? Repairs : Apps;
                if (r.app.terminal && emulator_draft_) sections |= Apps;
            }
            if (!sections) return show_trial();
            select_tab(review_tab_);
            for (auto &[section, toggle] : review_switches_) toggle->set_checked(sections & section, false);
        });
        card->add_full_widget(file, 36);
        card->add_full_widget(folder, 36);
        card->add_full_widget(trial_samples_, 200);
        card->add_full_widget(trial_details_, 150);
        card->add_full_widget(trial_status_, 28);
        for (auto &action : {trial_open_, trial_retry_, trial_cancel_, trial_review_}) card->add_full_widget(action, 36);
        page->add_card(card);
    }

    void build_apps_tab() {
        apps_tab_ = static_cast<int>(pages_.size());
        auto page = std::make_shared<TabPage>("DefaultAppsPage");
        auto terminal = std::make_shared<SectionCard>("Default terminal",
            "Desktop, F4 in Szponter and console applications. Select System default to reset.");
        emulator_list_->on_selected.connect([this](int i) { choose_emulator(i); });
        emulator_list_->on_activated.connect([this](int) { editing_emulator_ = true; });
        discard_emulator_->on_click.connect([this] { discard_emulator(); });
        terminal->add_full_widget(emulator_list_, 144);
        terminal->add_full_widget(discard_emulator_, 36);
        page->add_card(terminal);
        auto diagnostics = std::make_shared<SectionCard>("Broken local defaults",
            "Select a problem, then restore inheritance or choose an app below.");
        issue_list_->on_selected.connect([this](int i) {
            if (saving_ || i < 0 || size_t(i) >= issues_.size()) return;
            const auto &types = XdgRegistry::document_types();
            auto it = std::find(types.begin(), types.end(), std::next(issues_.begin(), i)->first);
            if (it == types.end()) return;
            editing_emulator_ = false;
            mime_index_ = static_cast<int>(it - types.begin());
            mime_types_->set_selected(mime_index_, false);
            show_apps();
            refresh_catalog();
        });
        review_repairs_->on_click.connect([this] {
            if (saving_ || repairs_.empty()) return;
            select_tab(review_tab_);
            for (auto &[section, toggle] : review_switches_) toggle->set_checked(section == Repairs, false);
        });
        diagnostics->add_full_widget(issue_list_, 144);
        diagnostics->add_full_widget(inherit_app_, 36);
        diagnostics->add_full_widget(review_repairs_, 36);
        page->add_card(diagnostics);
        auto card = std::make_shared<SectionCard>("Files and folders",
            "Ctrl/Shift: reset or discard for multiple types. Apply saves all edits.");
        mime_types_->on_activated.connect([this](int) { editing_emulator_ = false; });
        mime_types_->on_selected.connect([this](int i) {
            if (i < 0) return;
            editing_emulator_ = false;
            const auto &marks = mime_types_->selected_indices();
            mime_index_ = marks.size() == 1 ? *marks.begin() : i;
            set_status({});
            show_apps();
            refresh_catalog();
        });
        app_list_->on_selected.connect([this](int i) {
            if (i >= 0 && size_t(i) < handlers_.size()) choose_app(handlers_[i].id);
        });
        pin_app_->on_click.connect([this] {
            if (!handlers_.empty()) choose_app(handlers_.front().id);
        });
        inherit_app_->on_click.connect([this] {
            if (saving_ || active_tab_ != apps_tab_) return;
            editing_emulator_ = false;
            if (catalog_discard_) invalidate_catalog();
            for (int i : mime_types_->selected_indices()) {
                const auto &type = XdgRegistry::document_types()[i];
                if (issues_.count(type)) stage_app(type, {});
            }
            show_apps();
            mark_dirty(false);
        });
        card->add_full_widget(mime_types_, 180);
        card->add_full_widget(current_app_, 28);
        card->add_full_widget(pin_app_, 36);
        card->add_full_widget(app_list_, 144);
        add_catalog_refresh(card);
        page->add_card(card);
        build_trial(page);
        auto history = std::make_shared<SectionCard>("Association history",
            "Select a change, then Ctrl/Shift-select types. Restore saves immediately.");
        auto reload = button("Refresh association history");
        auto restore = button("Restore selected associations now");
        mime_rows_->set_multiple(true);
        mime_operations_->on_selected.connect([this](int i) { show_mime_operation(i); });
        reload->on_click.connect([this] { if (!saving_) load_mime_history(); });
        restore->on_click.connect([this] { restore_mime_history(); });
        history->add_full_widget(mime_operations_, 144);
        history->add_full_widget(reload, 36);
        history->add_full_widget(mime_rows_, 180);
        history->add_full_widget(restore, 36);
        page->add_card(history);
        pages_.push_back(page);
    }

    const std::string &selected_mime() const {
        return XdgRegistry::document_types()[mime_index_];
    }

    void discard_app(const std::string &mime) {
        tested_handlers_.erase(mime);
        if (app_drafts_.count(mime)) invalidate_trials(mime);
        selected_handlers_.erase(mime);
        inherited_base_.erase(mime);
        repairs_.erase(mime);
        app_drafts_.erase(mime);
        app_base_.erase(mime);
        imported_apps_.erase(mime);
    }

    void stage_app(const std::string &mime, const std::string &id) {
        invalidate_trials(mime);
        tested_handlers_.erase(mime);
        selected_handlers_.erase(mime);
        if (!id.empty() && mime == displayed_mime_) {
            if (auto app = XdgRegistry::find_by_id(handlers_, id)) selected_handlers_[mime] = *app;
        }
        imported_apps_.erase(mime);
        std::string stored;
        if (!issues_.count(mime) && app_versions_.at(mime).stored_default(stored) &&
            stored == (id.empty() ? id : id + ".desktop")) return discard_app(mime);
        // Only an explicit conflict decision may rebase an existing draft.
        if (app_base_.try_emplace(mime, app_versions_.at(mime)).second) {
            if (issues_.count(mime)) repairs_.emplace(mime, issues_.at(mime));
            else if (stored.empty()) {
                if (recovering()) inherited_base_[mime] = interrupted_defaults_[mime];
                else if (mime == displayed_mime_ && !handlers_.empty()) inherited_base_[mime] = handlers_.front().id;
            }
        }
        app_drafts_[mime] = id;
    }

    void choose_app(const std::string &id) {
        editing_emulator_ = false;
        const auto &mime = selected_mime();
        if (saving_ || active_tab_ != apps_tab_ || displayed_mime_ != mime ||
            mime_types_->selected_indices().size() != 1 || handlers_.empty()) return;
        if (catalog_discard_) invalidate_catalog();
        // Allow choosing the sample first. A change of handler always needs
        // a fresh preview and an explicit Open, even for the same desktop ID.
        if (!issues_.count(mime) && id == handlers_.front().id && app_versions_.at(mime).has_local_default()) discard_app(mime);
        else stage_app(mime, id);
        check_trial(false);
        show_apps();
        mark_dirty(false);
    }

    void show_apps() {
        validate_trials();
        show_trial();
        show_issues();
        mime_types_->refresh(app_versions_, app_drafts_);
        const auto &mime = selected_mime();
        const auto &marks = mime_types_->selected_indices();
        bool single = marks.size() == 1 && marks.count(mime_index_);
        bool ready = single && displayed_mime_ == mime && app_versions_.count(mime);
        bool local = ready && !issues_.count(mime) && app_versions_.at(mime).has_local_default();
        inherit_app_->set_enabled(std::any_of(marks.begin(), marks.end(), [this](int i) {
            return issues_.count(XdgRegistry::document_types()[i]);
        }));
        app_list_->set_enabled(ready && !handlers_.empty());
        pin_app_->set_enabled(ready && !local && !handlers_.empty());
        current_app_->set_color(current_theme().text_primary());
        current_app_->set_font(current_theme().default_font());
        if (!ready) {
            app_list_->set_entries({});
            current_app_->set_text(single ? tr("Loading applications…") :
                tr("Selected types: ") + std::to_string(marks.size()) + tr(" — Reset restores inheritance."));
            return;
        }
        auto current = handlers_.empty() ? tr("No compatible application installed") :
            tr("Current: ") + handlers_.front().name + " (" + handlers_.front().id + ")";
        auto draft = app_drafts_.find(mime);
        std::vector<ListEntry> entries;
        int selected = -1;
        for (const auto &app : handlers_) {
            if (draft == app_drafts_.end() ? entries.empty() && !issues_.count(mime) : app.id == draft->second)
                selected = static_cast<int>(entries.size());
            entries.push_back({app.name, app.id, app.icon});
        }
        if (draft != app_drafts_.end() && !draft->second.empty() && selected < 0)
            current += "  •  " + draft->second + " — " + tr("Unavailable");
        current_app_->set_text(current);
        app_list_->set_entries(std::move(entries), true);
        app_list_->set_selected(selected, false);
    }

    int presets_tab_{-1};
    std::vector<std::string> preset_names_;
    std::shared_ptr<TextBox> preset_name_{std::make_shared<TextBox>()};
    std::shared_ptr<ListBox> preset_list_{std::make_shared<ListBox>()}, differences_{std::make_shared<ListBox>()};
    std::array<std::shared_ptr<Switch>, SettingsPresets::Count> sections_;
    std::shared_ptr<Switch> desktop_section_{std::make_shared<Switch>("", true)};
    enum PinMode { RestorePins, LocalPins, InheritPins };
    SettingsPins::Preview pin_preview_;
    SettingsPins::Guard imported_pins_;
    std::optional<Appearance> local_pins_;
    std::shared_ptr<SegmentedControl> pin_mode_{std::make_shared<SegmentedControl>()};
    std::shared_ptr<ListBox> pin_comparison_{std::make_shared<ListBox>()}, replacements_{std::make_shared<ListBox>()};
    std::vector<std::string> replacement_ids_;
    std::shared_ptr<Button> replace_pin_, skip_pin_, reset_pin_, refresh_import_pins_;
    std::shared_ptr<Button> cancel_import_;
    std::shared_ptr<Switch> export_shell_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> include_shell_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Label> shell_summary_{std::make_shared<Label>()};
    std::shared_ptr<SegmentedControl> shell_target_{std::make_shared<SegmentedControl>()};
    std::string backup_shell_;
    std::vector<ShellTransfer::Program> local_shells_;
    static constexpr auto shell_changed = "Shell changed or unavailable. Import the backup again.";
    std::shared_ptr<Switch> export_wallpaper_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> include_wallpaper_{std::make_shared<Switch>("", false)};
    std::shared_ptr<WallpaperPreviewWidget> backup_preview_{std::make_shared<WallpaperPreviewWidget>()};
    bool portable_{};
    static constexpr auto profile_changed = "Account profile changed. Reopen Settings and import again.";
    static constexpr auto backup_changed = "Backup changed. Import it again.";
    // Journal order: appearance, terminal, session. Staged values retain
    // their own versions even after closing or replacing the preview.
    std::array<FileSnapshot, 3> backup_profiles_;
    struct ImportField {
        std::string value, source;
        file_version_t version;
        FileSnapshot profile;
        std::optional<ShellTransfer::Program> shell{};
        bool local_shell{};
        std::shared_ptr<const RegionalRecovery::Entry> recovery{};
        std::string preset_name{};
        std::string recipe{};

        bool shell_matches() const {
            if (!shell) return true;
            if (!local_shell) return shell->matches();
            file_version_t now{};
            return shell->probe(now) && session_same_version(&now, &shell->version);
        }
    };
    SettingsDraft::Recipe import_recipe() const {
        SettingsDraft::Recipe recipe;
        recipe.version(preset_file_.base);
        recipe.number(history_local_.has_value());
        recipe.number(backup_hash_);
        return recipe;
    }
    std::optional<ImportField> imported_emulator_;
    struct SearchImport {
        Launcher::Edit edit;
        ImportField guard;
    };
    std::optional<SearchImport> search_draft_;
    Launcher::Snapshot export_queries_, local_queries_;
    Launcher::Section backup_queries_;
    Launcher::Transfer incoming_queries_;
    std::vector<bool> query_marks_, replace_queries_;
    std::shared_ptr<Switch> export_queries_toggle_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> export_scope_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> import_scope_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> restore_catalog_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> export_queries_list_{std::make_shared<ListBox>()};
    std::shared_ptr<ListBox> queries_list_{std::make_shared<ListBox>()}, query_paths_{std::make_shared<ListBox>()};
    std::shared_ptr<TextBox> query_name_{std::make_shared<TextBox>()};
    static constexpr auto search_error = "Launcher profile or folders changed. Reopen the backup and review searches.";

    void show_query_export(int index) {
        std::vector<ListEntry> rows;
        for (size_t i = 0; i < query_marks_.size(); ++i) {
            const auto &entry = export_queries_.entries[i];
            rows.push_back({tr(query_marks_[i] ? "Included" : "Excluded") + " · " + entry.name, entry.query, {}});
        }
        export_queries_list_->set_entries(std::move(rows));
        export_queries_list_->set_selected(index, false);
    }

    void reset_query_export(bool enabled) {
        export_queries_ = {};
        query_marks_.clear();
        if (enabled) {
            if (!export_queries_.capture(true, false) || export_queries_.entries.empty()) {
                export_queries_toggle_->set_checked(false, false);
                set_status(tr("No readable desktop searches."), true);
            } else query_marks_.resize(export_queries_.entries.size());
        } else export_queries_toggle_->set_checked(false, false);
        show_query_export(0);
    }

    void select_query(int i) {
        std::vector<ListEntry> folders;
        query_name_->set_text({});
        if (size_t(i) < incoming_queries_.rows.size()) {
            const auto &row = incoming_queries_.rows[i];
            query_name_->set_text(row.entry.name);
            if (row.source != "ALL") for (const auto &path : incoming_queries_.choices(row))
                folders.push_back({path, {}, {}});
        }
        query_paths_->set_entries(std::move(folders));
    }

    void show_queries(int index = 0) {
        std::vector<ListEntry> rows;
        static constexpr const char *kinds[] = {"Any", "Directory", "File", "Text", "Image", "Content"};
        static constexpr const char *scopes[] = {"both", "standard", "bookmarks"};
        for (size_t i = 0; i < incoming_queries_.rows.size(); ++i) {
            const auto &row = incoming_queries_.rows[i];
            const auto &e = row.entry;
            bool conflict = incoming_queries_.conflict(i, local_queries_.entries);
            auto action = !row.selected ? "Skip" : replace_queries_[i] ? "Replace" : "Append";
            auto path = row.missing() ? tr("Choose folder") + ": " + row.source : e.location.empty() ? "ALL" : e.location;
            rows.push_back({tr(action) + " · " + e.name + (conflict ? " · " + tr("Same name") : "") + " · " + path,
                            e.query + " · " + tr(kinds[unsigned(e.kind)]) + " · " + tr(scopes[unsigned(e.scope)]) +
                            " · " + e.minimum + "…" + e.maximum + " · " + e.from + "…" + e.to, {}});
        }
        if (backup_queries_.catalog && local_queries_.searches.path.empty()) rows.push_back({tr(search_error), {}, {}});
        if (!backup_queries_.scope.empty()) rows.push_back({tr("Default launcher scope"),
            local_queries_.defaults.path.empty() ? tr("Unavailable") :
            tr(local_queries_.scope) + " → " + tr(backup_queries_.scope), {}});
        queries_list_->set_entries(std::move(rows));
        queries_list_->set_selected(index, false);
        select_query(index);
    }

    void read_queries(Launcher::Section section) {
        backup_queries_ = std::move(section);
        incoming_queries_ = {};
        local_queries_ = {};
        import_scope_->set_checked(false, false);
        restore_catalog_->set_checked(false, false);
        bool catalog = backup_queries_.catalog.has_value(), scope = !backup_queries_.scope.empty();
        if (backup_queries_ && !local_queries_.capture(catalog, scope)) {
            // A pending launcher edit must not prevent a scope-only restore.
            if (catalog && scope && local_queries_.capture(false, true)) catalog = false;
            else if (catalog && scope && local_queries_.capture(true, false)) scope = false;
            else { local_queries_ = {}; catalog = scope = false; }
        }
        if (catalog && !backup_queries_.catalog->empty() && !incoming_queries_.decode(*backup_queries_.catalog))
            catalog = false;
        import_scope_->set_enabled(scope);
        restore_catalog_->set_enabled(catalog && history_local_.has_value());
        for (auto &row : incoming_queries_.rows) row.selected = false;
        replace_queries_.assign(incoming_queries_.rows.size(), false);
        show_queries();
    }

    enum class QueryAction { Include, Replace, Skip, Rename, Map };
    struct CatalogPanel {
        std::shared_ptr<Switch> include = std::make_shared<Switch>("", false);
        std::shared_ptr<Switch> full = std::make_shared<Switch>("", false);
        std::shared_ptr<ListBox> list = std::make_shared<ListBox>(), details = std::make_shared<ListBox>();
        std::shared_ptr<TextBox> name = std::make_shared<TextBox>(), folder = std::make_shared<TextBox>();
        Searches::Edit preview;
        std::optional<Searches::Edit> draft;
        ImportField guard{};
        bool readable{};
    };
    std::array<CatalogPanel, Searches::Count> catalogs_;
    Searches::Sections backup_catalogs_;
    Searches::FileExport file_export_;
    std::shared_ptr<ListBox> file_export_list_ = std::make_shared<ListBox>();
    std::shared_ptr<ListBox> file_export_details_ = std::make_shared<ListBox>();

    static std::string describe(const Searches::FM::Definition &d) {
        return tr(d.contents ? "Document text" : "File names") + (d.exact ? " · " + tr("Match case") : "") +
               (d.hidden ? " · " + tr("Hidden files") : "") + " · " + d.query;
    }
    static std::string describe(const Searches::Term::Entry &e) {
        return tr(e.regex ? "Regular expression" : "Literal text") + (e.exact ? " · " + tr("Match case") : "") +
               (e.words ? " · " + tr("Whole words") : "") + " · " + e.query;
    }
    void select_file_export(size_t index) {
        const auto &files = file_export_.reviewed.files;
        std::vector<ListEntry> details;
        if (index < files.size()) {
            const auto &definition = std::next(files.begin(), index)->second;
            auto hint = Searches::hint(definition.base.path);
            append_text(details, hint.empty() ? tr("Folder omitted. Choose a folder on import.") : "~" + hint);
            append_text(details, describe(definition));
        }
        file_export_details_->set_entries(std::move(details));
    }
    void show_file_export(int index) {
        std::vector<ListEntry> rows;
        for (const auto &[name, definition] : file_export_.reviewed.files)
            rows.push_back({tr(file_export_.selected.count(name) ? "Included" : "Excluded") + " · " + name,
                            definition.query, {}});
        file_export_list_->set_entries(std::move(rows));
        file_export_list_->set_selected(index, false);
        select_file_export(index);
    }
    void reset_file_export(bool enabled) {
        if (!enabled || !file_export_.load()) {
            file_export_ = {};
            catalogs_[Searches::Files].include->set_checked(false, false);
            if (enabled) set_status(tr("No readable Szponter searches."), true);
        }
        show_file_export(0);
    }
    static std::string local_search(const Searches::Edit &edit, const std::string &name) {
        auto it = edit.base.files.find(name);
        if (it != edit.base.files.end()) return it->second.base.path + " · " + describe(it->second);
        auto e = Searches::Term::named(edit.base.terminal, name);
        return e ? describe(*e) : "";
    }
    void select_catalog_row(Searches::App app, size_t i) {
        auto &panel = catalogs_[app];
        panel.name->set_text({});
        panel.folder->set_text({});
        std::vector<ListEntry> details;
        if (i < panel.preview.rows.size()) {
            const auto &r = panel.preview.rows[i];
            panel.name->set_text(r.name);
            panel.folder->set_text(r.mapped.path.empty() ? r.suggested() : r.mapped.path);
            append_text(details, r.original + " · " + (app == Searches::Files ? describe(r.file) : describe(r.terminal)));
            if (panel.preview.conflict(r.name)) append_text(details, tr("Same name") + ": " + local_search(panel.preview, r.name));
        }
        panel.details->set_entries(std::move(details));
    }
    void show_catalog(Searches::App app, int index = 0) {
        auto &p = catalogs_[app];
        std::vector<ListEntry> rows;
        for (const auto &r : p.preview.rows) {
            auto label = tr(!r.selected ? "Skip" : r.replace ? "Replace" : "Append");
            if (p.preview.conflict(r.name)) label += " · " + tr("Same name");
            std::string detail = describe(r.terminal);
            if (app == Searches::Files) {
                auto path = r.mapped.path.empty() ? r.suggested() : r.mapped.path;
                detail = (r.mapped.path.empty() ? tr("Choose folder") + " · " :
                          r.current() ? "✓ " : tr("Unavailable") + " · ") + path;
            }
            rows.push_back({label + " · " + r.name, detail, {}});
        }
        if (backup_catalogs_[app] && rows.empty()) rows.push_back({tr(p.readable ? "Empty catalog" : Searches::changed), {}, {}});
        p.list->set_entries(std::move(rows));
        p.list->set_selected(index, false);
        select_catalog_row(app, index);
    }
    void read_catalog(Searches::App app) {
        auto &p = catalogs_[app];
        p.preview = {};
        p.readable = backup_catalogs_[app] && p.preview.read(app, *backup_catalogs_[app]);
        if (p.readable && app == Searches::Files) Searches::resolve_home_folders(p.preview);
        p.full->set_checked(false, false);
        p.full->set_enabled(p.readable && history_local_.has_value());
        show_catalog(app);
    }
    void change_catalog(Searches::App app, QueryAction action) {
        auto &p = catalogs_[app];
        size_t i = p.list->selected();
        if (i >= p.preview.rows.size()) return;
        auto &r = p.preview.rows[i];
        if (action == QueryAction::Map) {
            Searches::Directory location{p.folder->text(), {}};
            if (!Searches::inspect(location.path, location.identity)) return set_status(tr("Choose an accessible folder owned by you under HOME."), true);
            r.mapped = std::move(location);
        } else {
            auto name = action == QueryAction::Rename ? p.name->text() : r.original;
            if (action != QueryAction::Skip) {
                if (name.empty() || (action != QueryAction::Replace && p.preview.conflict(name)) ||
                    std::any_of(p.preview.rows.begin(), p.preview.rows.end(), [&](const auto &other) {
                        return &other != &r && other.selected && other.name == name;
                    })) return set_status(tr("Name conflict. Rename, replace or skip the search."), true);
                if (app == Searches::Files && (!Searches::FM::valid_text(name, 128) || !r.current()))
                    return set_status(tr("Check the search name and choose a valid folder."), true);
            }
            r.name = name;
            r.selected = action != QueryAction::Skip;
            r.replace = action == QueryAction::Replace && p.preview.conflict(name);
        }
        show_catalog(app, i);
    }
    void stage_catalog(Searches::App app) {
        auto &p = catalogs_[app];
        if (p.draft) return set_status(tr("Apply or revert staged searches first."), true);
        if (!portable_ || !p.readable || !preset_file_.matches(preset_file_.base)) return set_status(tr(backup_changed), true);
        auto edit = p.preview;
        if (auto error = edit.prepare(app, history_local_ && p.full->is_checked())) return set_status(tr(error), true);
        auto recipe = import_recipe();
        recipe.version(edit.base.parent);
        recipe.version(edit.base.file.base);
        recipe.number(edit.full);
        for (const auto &row : edit.rows) {
            recipe.number(row.selected);
            if (!row.selected) continue;
            recipe.text(row.name);
            recipe.number(row.replace);
            if (app == Searches::Files) recipe.folder(row.mapped.path, row.mapped.identity);
        }
        if (app == Searches::Terminal) {
            Searches::Term::Catalog entries;
            if (!Searches::Term::decode(edit.content, entries, true)) return set_status(tr(Searches::changed), true);
            recipe.number(entries.size());
            for (const auto &entry : entries) recipe.text(entry.id);
        }
        p.guard = {{}, preset_file_.path, preset_file_.base, edit.base.file};
        p.guard.recipe = std::move(recipe.bytes);
        p.draft = std::move(edit);
        review_imports_.erase(catalog_section(app));
        mark_dirty(false);
        if (!flush_draft()) return;
        set_status(tr("Sections loaded. Click Apply to save all drafts."));
    }
    void change_query(QueryAction action) {
        size_t i = queries_list_->selected();
        if (i >= incoming_queries_.rows.size()) return;
        auto &row = incoming_queries_.rows[i];
        if (action == QueryAction::Map) {
            auto paths = incoming_queries_.choices(row);
            size_t path = query_paths_->selected();
            if (row.source == "ALL" || path >= paths.size()) return;
            incoming_queries_.map(row, paths[path]);
        } else {
            if (action == QueryAction::Rename) row.entry.name = query_name_->text();
            row.selected = action != QueryAction::Skip;
            replace_queries_[i] = action == QueryAction::Replace;
        }
        show_queries(i);
    }

    void stage_queries() {
        if (search_draft_) return set_status(tr("Apply or revert staged desktop searches first."), true);
        if (!portable_ || !backup_queries_ || !preset_file_.matches(preset_file_.base)) return set_status(tr(backup_changed), true);
        Launcher::Edit edit;
        edit.base = local_queries_;
        bool full = history_local_ && backup_queries_.catalog && restore_catalog_->is_checked();
        SettingsDraft::Recipe choices;
        auto next = full ? Launcher::Catalog::List{} : edit.base.entries;
        for (size_t i = 0; i < incoming_queries_.rows.size(); ++i) {
            const auto &row = incoming_queries_.rows[i];
            choices.number(full || row.selected);
            if (!full && !row.selected) continue;
            auto entry = row.entry;
            if (row.missing() || !entry.valid()) return set_status(tr("Check the search name and choose a valid folder."), true);
            auto key = SzpontDesktop::search_key(entry.name);
            auto found = std::find_if(next.begin(), next.end(), [&](const auto &e) { return SzpontDesktop::search_key(e.name) == key; });
            if (Launcher::Catalog::duplicate(edit.imported, entry.name) || (found != next.end() && !replace_queries_[i]))
                return set_status(tr("Name conflict. Rename, replace or skip the search."), true);
            if (getentropy(&entry.revision, sizeof(entry.revision)) || !entry.revision) return set_status(tr(search_error), true);
            choices.text(entry.name);
            choices.folder(entry.location, entry.directory);
            choices.number(entry.revision);
            choices.number(replace_queries_[i]);
            edit.imported.push_back(entry);
            if (found == next.end()) next.push_back(entry);
            else *found = entry;
        }
        if ((full && !next.empty()) || (full && !edit.base.entries.empty()) || !edit.imported.empty()) {
            edit.content = Launcher::Catalog::encode(next);
            Launcher::Catalog::List checked;
            if (edit.content.size() > 40960 || !Launcher::Catalog::decode(edit.content, checked))
                return set_status(tr("Too many desktop searches (maximum 32)."), true);
        } else edit.base.searches = {};
        if (import_scope_->is_checked()) edit.scope = backup_queries_.scope;
        else { edit.base.defaults = {}; edit.base.scope.clear(); }
        if (edit.content.empty() && edit.scope.empty()) return set_status(tr("Select searches or the default scope."), true);
        if (!edit.base.matches() || !edit.current()) return set_status(tr(search_error), true);
        auto profile = edit.content.empty() ? edit.base.defaults : edit.base.searches;
        auto recipe = import_recipe();
        recipe.version(edit.base.parent);
        recipe.number(!edit.content.empty());
        recipe.number(!edit.scope.empty());
        recipe.version(edit.base.searches.base);
        recipe.version(edit.base.defaults.base);
        recipe.number(full && !edit.content.empty());
        if (!edit.content.empty()) recipe.bytes += choices.bytes;
        search_draft_ = SearchImport{std::move(edit), {{}, preset_file_.path, preset_file_.base, profile}};
        search_draft_->guard.recipe = std::move(recipe.bytes);
        review_imports_.erase(LauncherSection);
        mark_dirty(false);
        if (!flush_draft()) return;
        set_status(tr("Sections loaded. Click Apply to save all drafts."));
    }
    struct ClipImport {
        Clips::Snapshot base;
        Clips::Section desired;
        ImportField guard;
    };
    std::optional<ClipImport> clip_draft_;
    Clips::Snapshot export_clips_;
    std::vector<bool> export_marks_;
    Clips::Plan clips_;
    std::vector<int> clip_matches_;
    std::shared_ptr<Switch> export_text_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> mark_text_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> export_list_{std::make_shared<ListBox>()}, export_text_view_{std::make_shared<ListBox>()};
    std::shared_ptr<ListBox> clip_list_{std::make_shared<ListBox>()}, clip_local_{std::make_shared<ListBox>()};
    std::shared_ptr<ListBox> clip_text_{std::make_shared<ListBox>()}, local_text_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> append_clip_, replace_clip_, skip_clip_, stage_clips_;
    static constexpr auto clip_error = "Pinned snippets changed or unavailable. Revert staged snippets and reopen the backup.";

    static void append_text(std::vector<ListEntry> &rows, const std::string &text) {
            // Bound each row even for a single very long line. Keep line and
            // tab boundaries visible without editing the underlying UTF-8.
            std::string line;
            for (unsigned char c : text) {
                if (line.size() >= 32 && (c & 0xc0) != 0x80) {
                    rows.push_back({std::move(line), {}, {}});
                    line.clear();
                }
                if (c == '\n') line += "↵";
                else if (c == '\r') line += "␍";
                else if (c == '\t') line += "⇥";
                else line += c < 32 || c == 127 ? '?' : char(c);
            }
            if (!line.empty()) rows.push_back({std::move(line), {}, {}});
    }
    static void show_text(const std::shared_ptr<ListBox> &view, const Clips::Entry *entry) {
        std::vector<ListEntry> rows;
        if (entry) {
            rows.push_back({entry->name, std::to_string(entry->text.size()) + " B", {}});
            append_text(rows, entry->text);
        }
        view->set_entries(std::move(rows));
    }

    void sync_export_text(int index) {
        bool valid = size_t(index) < export_marks_.size();
        mark_text_->set_enabled(valid);
        mark_text_->set_checked(valid && export_marks_[index], false);
        show_text(export_text_view_, valid ? &export_clips_.entries[index] : nullptr);
    }

    void show_export_text(int index = 0) {
        std::vector<ListEntry> rows;
        for (size_t i = 0; i < export_marks_.size(); ++i) {
            const auto &entry = export_clips_.entries[i];
            rows.push_back({tr(export_marks_[i] ? "Included" : "Excluded") + " · " + entry.name,
                            std::to_string(entry.text.size()) + " B", {}});
        }
        export_list_->set_entries(std::move(rows));
        export_list_->set_selected(index, false);
        sync_export_text(index);
    }

    void reset_export_text(bool enabled) {
        export_clips_ = {};
        if (enabled && (!export_clips_.capture() || export_clips_.entries.empty())) {
            set_status(tr("No readable pinned snippets. Check the desktop and retry."), true);
            export_clips_ = {};
            enabled = false;
        }
        export_text_->set_checked(enabled, false);
        export_marks_.assign(export_clips_.entries.size(), false);
        show_export_text();
    }

    void select_local_clip(int index) {
        bool valid = size_t(index) < clip_matches_.size();
        const auto *local = valid ? &clips_.base.entries[clip_matches_[index]] : nullptr;
        int source = clip_list_->selected();
        replace_clip_->set_enabled(local && !clip_draft_ && size_t(source) < clips_.incoming.size() &&
            std::find(clips_.base.entries.begin(), clips_.base.entries.end(), clips_.incoming[source]) == clips_.base.entries.end());
        show_text(local_text_, local);
    }

    void select_clip(int index) {
        clip_matches_.clear();
        std::vector<ListEntry> rows;
        bool valid = !clip_draft_ && size_t(index) < clips_.incoming.size() && !clips_.base.directory.empty();
        const auto *entry = valid ? &clips_.incoming[index] : nullptr;
        show_text(clip_text_, entry);
        int selected = 0;
        bool identical = false;
        if (entry) for (size_t i = 0; i < clips_.base.entries.size(); ++i) {
            const auto &local = clips_.base.entries[i];
            if (!Clips::collision(local, *entry)) continue;
            if (local == *entry) identical = true;
            if (clips_.targets[index] == int(i)) selected = int(rows.size());
            clip_matches_.push_back(i);
            std::string reason;
            if (local.key == entry->key) reason += "ID · ";
            if (local.name == entry->name) reason += tr("Same name") + " · ";
            if (local.text == entry->text) reason += tr("Same text") + " · ";
            rows.push_back({"#" + std::to_string(i + 1) + " " + local.name, reason + std::to_string(local.text.size()) + " B", {}});
        }
        if (valid && rows.empty()) rows.push_back({tr("No local collision"), {}, {}});
        clip_local_->set_entries(std::move(rows));
        clip_local_->set_selected(selected, false);
        select_local_clip(selected);
        append_clip_->set_enabled(valid && !identical && !clip_draft_);
        skip_clip_->set_enabled(valid && !clip_draft_);
    }

    void show_clips(int index = 0) {
        std::vector<ListEntry> rows;
        bool chosen = false;
        if (clip_draft_) {
            rows.push_back({tr("Pinned snippets staged. Apply or revert them."), {}, {}});
            index = -1;
        }
        else if (clips_.incoming.empty()) rows.push_back({tr("No pinned snippets in backup."), {}, {}});
        else if (clips_.base.directory.empty()) rows.push_back({tr(clip_error), {}, {}});
        else for (size_t i = 0; i < clips_.incoming.size(); ++i) {
            const auto &entry = clips_.incoming[i];
            int target = clips_.targets[i];
            chosen |= target != Clips::Plan::skip;
            auto action = target >= 0 ? tr("Replace") + " #" + std::to_string(target + 1) :
                          tr(target == Clips::Plan::skip ? "Skip" : "Append");
            rows.push_back({action + " · " + entry.name, std::to_string(entry.text.size()) + " B", {}});
        }
        clip_list_->set_entries(std::move(rows));
        clip_list_->set_selected(index, false);
        select_clip(index);
        stage_clips_->set_enabled(chosen && !clip_draft_);
    }

    void read_clips(Clips::Section entries) {
        clips_ = {};
        clips_.incoming = std::move(entries);
        clips_.targets.assign(clips_.incoming.size(), Clips::Plan::skip);
        if (!clips_.incoming.empty() && !clips_.base.capture()) clips_.base = {};
        show_clips();
    }

    void choose_clip(int target) {
        int i = clip_list_->selected();
        if (clip_draft_ || size_t(i) >= clips_.incoming.size()) return;
        clips_.choose(i, target);
        show_clips(i);
    }

    void refresh_clips() {
        if (!portable_ || clips_.incoming.empty()) return;
        if (!preset_file_.matches(preset_file_.base)) return set_status(tr(backup_changed), true);
        if (clip_draft_) return set_status(tr("Pinned snippets staged. Apply or revert them."), true);
        read_clips(std::move(clips_.incoming));
        if (clips_.base.directory.empty()) return set_status(tr(clip_error), true);
        set_status(tr("Local snippets refreshed. Choose the texts again."));
    }

    void stage_clips() {
        if (clip_draft_ || !portable_ || !preset_file_.matches(preset_file_.base)) return set_status(tr(backup_changed), true);
        if (!clips_.base.matches()) return set_status(tr(clip_error), true);
        Clips::Section desired;
        if (!clips_.result(desired)) return set_status(tr("No change or too many snippets (32 entries, 1 MiB)."), true);
        FileSnapshot profile;
        profile.path = clips_.base.path();
        profile.base = clips_.base.revision;
        clip_draft_ = ClipImport{clips_.base, std::move(desired), {{}, preset_file_.path, preset_file_.base, profile}};
        auto recipe = import_recipe();
        recipe.version(clips_.base.parent);
        recipe.version(profile.base);
        for (int target : clips_.targets) recipe.number(target - Clips::Plan::skip);
        for (const auto &entry : clip_draft_->desired) recipe.number(entry.key);
        clip_draft_->guard.recipe = std::move(recipe.bytes);
        review_imports_.erase(SnippetSection);
        show_clips(clip_list_->selected());
        mark_dirty(false);
        if (!flush_draft()) return;
        set_status(tr("Sections loaded. Click Apply to save all drafts."));
    }
    struct RuleEdit {
        PlacementStore::RuleSnapshot base;
        Rules::Values changes;
        std::map<std::string, std::pair<std::string, file_version_t>> sources;

        void set(const PlacementStore::RuleSnapshot &seen, const std::string &id, unsigned target) {
            if (changes.empty()) base = seen;
            auto current = Rules::get(seen.values, id);
            if (current) base.values[id] = current;
            else base.values.erase(id);
            if (seen.conflicts.count(id)) base.conflicts[id] = seen.conflicts.at(id);
            else base.conflicts.erase(id);
            sources.erase(id);
            if (current == target) changes.erase(id);
            else changes[id] = target;
        }

        bool sources_match() const {
            for (const auto &[id, source] : sources)
                if (!settings_matches(source.first.c_str(), &source.second)) return false;
            return true;
        }

        bool matches(const PlacementStore::RuleSnapshot &now) const {
            if (now.directory != base.directory || !sources_match()) return false;
            auto merged = now.values;
            for (const auto &[id, target] : changes) {
                auto current = Rules::get(now.values, id);
                if (current != target && current != Rules::get(base.values, id)) return false;
                if (now.conflicts.count(id) && (!base.conflicts.count(id) || base.conflicts.at(id) != target ||
                    now.conflicts.at(id) != target)) return false;
                if (target) merged[id] = target;
                else merged.erase(id);
            }
            return merged.size() <= Rules::limit;
        }
    } rule_edit_;
    PlacementStore::RuleSnapshot live_rules_, preview_rules_, interrupted_rules_;
    Desks::Profile rule_names_;
    RuleSection backup_rules_;
    Rules::Values selected_rules_;
    std::map<std::string, bool> skipped_rules_;
    std::vector<std::string> rule_ids_, preview_ids_;
    std::shared_ptr<Button> keep_rule_;
    std::shared_ptr<ListBox> rule_apps_{std::make_shared<ListBox>()}, rule_targets_{std::make_shared<ListBox>()},
                             rule_imports_{std::make_shared<ListBox>()};
    std::shared_ptr<Switch> export_rules_{std::make_shared<Switch>("", true)},
                            export_rule_{std::make_shared<Switch>("", true)},
                            include_rule_{std::make_shared<Switch>("", false)};
    static constexpr auto rule_error = "Workspace rules changed or unavailable. Refresh Desktop and review the assignments.";

    std::string rule_label(unsigned target) const {
        if (!target) return tr("No rule");
        const auto &name = rule_names_.names[target - 1];
        auto number = std::to_string(target);
        return tr("Workspace") + " " + number + (name == number ? "" : " · " + name);
    }

    Keys::Profile shortcuts_;
    Bindings::Snapshot shortcut_base_;
    bool shortcut_readable_{};
    std::optional<SettingsDraft::Shortcuts> shortcut_draft_;
    SettingsDraft::Shortcuts interrupted_keys_;
    Bindings::Section backup_keys_;
    FileSnapshot import_log_, reviewed_import_;
    Bindings::Section recovery_other_, suspended_keys_;
    SettingsPins::Guard suspended_apps_;
    std::shared_ptr<Button> review_before_, review_proposed_, forget_import_;
    std::shared_ptr<Label> import_state_{std::make_shared<Label>()};
    Bindings::Snapshot key_base_;
    SettingsPins::Guard key_apps_;
    std::array<bool, std::size(Keys::definitions)> key_marks_{};
    bool keys_readable_{};
    std::shared_ptr<ListBox> key_compare_{std::make_shared<ListBox>()};
    std::shared_ptr<Switch> export_keys_{std::make_shared<Switch>("", true)}, include_key_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> save_keys_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Button> restore_keys_, select_all_keys_;
    std::unique_ptr<SettingsHistory::Store> key_history_;
    static constexpr auto keys_changed = "Shortcuts changed elsewhere. Review and retry.";

    bool missing_key_app(size_t i) const {
        auto &def = Keys::definitions[i];
        return def.action == Keys::Action::Launch && !key_apps_.entries.count(backup_keys_->apps[def.index]);
    }

    bool changed_key(size_t i) const {
        return (!recovery_other_ || Bindings::differs(*backup_keys_, *recovery_other_, i)) &&
               Bindings::differs(key_base_.profile, *backup_keys_, i);
    }

    void clear_import_review() {
        if (!recovery_other_) return;
        recovery_other_.reset();
        reviewed_import_ = {};
        backup_keys_ = std::exchange(suspended_keys_, {});
        key_apps_ = std::move(suspended_apps_);
        import_state_->set_text(tr(import_log_.base.filesystem ? "Interrupted shortcut import. Review keyboard shortcuts below." :
                                   "No interrupted shortcut import."));
        reset_key_preview();
    }

    void review_import(bool before) {
        if (saving_ || shortcut_timer_ || !import_log_.base.filesystem) return;
        Bindings::Interrupted change;
        SettingsHistory::Store store;
        FileSnapshot file;
        if (!store.open_history() || !store.read_import(file) || !session_same_version(&file.base, &import_log_.base) ||
            !change.decode_record(file.data)) return set_status(tr(SettingsHistory::invalid), true);
        reviewed_import_ = std::move(file);
        if (!recovery_other_) {
            suspended_keys_ = std::move(backup_keys_);
            suspended_apps_ = std::move(key_apps_);
        }
        backup_keys_ = before ? change.before : change.proposed;
        recovery_other_ = before ? change.proposed : change.before;
        SettingsPins::Preview apps;
        apps.scan();
        key_apps_.entries = std::move(apps.available);
        reset_key_preview();
        import_state_->set_text(tr(before ? "Current → before interruption" : "Current → proposed shortcuts"));
    }

    void discard_key_import() {
        if (saving_ || shortcut_timer_) return;
        bool removed;
        {
            SettingsHistory::Store store;
            removed = store.open_history() && store.discard_import(import_log_);
        }
        if (removed) clear_import_review();
        refresh_history();
        set_status(tr(removed ? "Recovery record discarded. Shortcuts unchanged." : SettingsHistory::unavailable), !removed);
    }

    void select_key_import(int row) {
        bool valid = keys_readable_ && row >= 0 && size_t(row) < key_marks_.size();
        include_key_->set_enabled(valid && !shortcut_timer_ && changed_key(row) && (key_marks_[row] || !missing_key_app(row)));
        include_key_->set_checked(valid && key_marks_[row], false);
    }

    Keys::Profile merged_keys() const {
        auto result = key_base_.profile;
        for (size_t i = 0; i < key_marks_.size(); ++i) if (key_marks_[i]) {
            result.keys[i] = backup_keys_->keys[i];
            auto &def = Keys::definitions[i];
            if (def.action == Keys::Action::Launch) result.apps[def.index] = backup_keys_->apps[def.index];
        }
        return result;
    }

    void show_key_preview() {
        int row = key_compare_->selected();
        std::vector<ListEntry> rows;
        bool selected = false, blocked = false, differences = false;
        if (!keys_readable_) rows.push_back({tr(backup_keys_ ? "Shortcut profile unreadable. Restore defaults to repair it." :
                                                "No keyboard shortcuts in this selection."), {}, {}});
        else {
            auto merged = merged_keys();
            for (size_t i = 0; i < key_marks_.size(); ++i) {
                auto &def = Keys::definitions[i];
                auto label = tr(def.label);
                if (key_marks_[i]) { selected = true; label = "✓ " + label; }
                bool relevant = !recovery_other_ || Bindings::differs(*backup_keys_, *recovery_other_, i);
                int other = relevant ? merged.conflict(i, Keys::parse(backup_keys_->keys[i])) : -1;
                if (relevant && missing_key_app(i)) label += " — " + tr("Unavailable");
                else if (other >= 0) label += " — " + tr("Shortcut already used by") + ": " + tr(Keys::definitions[other].label);
                if (key_marks_[i] && (other >= 0 || missing_key_app(i))) blocked = true;
                auto detail = SettingsDraft::Shortcuts::field(key_base_.profile, i);
                if (changed_key(i)) {
                    differences = true;
                    detail += " → " + SettingsDraft::Shortcuts::field(*backup_keys_, i);
                }
                rows.push_back({label, detail, {}});
            }
        }
        key_compare_->set_entries(std::move(rows), true);
        key_compare_->set_selected(row, false);
        select_key_import(row);
        select_all_keys_->set_enabled(differences && !shortcut_timer_);
        restore_keys_->set_enabled(selected && !blocked && !shortcut_timer_);
    }

    void reset_key_preview() {
        key_marks_.fill(false);
        keys_readable_ = backup_keys_ && key_base_.capture();
        key_compare_->set_selected(keys_readable_ ? 0 : -1, false);
        show_key_preview();
    }

    void import_keys() {
        if (saving_ || recovering() || shortcut_timer_ || !keys_readable_) return;
        if (shortcut_draft_) return set_status(tr("Apply or revert shortcut edits first."), true);
        if (!recovery_other_ && import_log_.base.filesystem)
            return set_status(tr("Interrupted shortcut import. Review keyboard shortcuts below."), true);
        const auto &source = recovery_other_ ? reviewed_import_ : preset_file_;
        SettingsPresets::Store store;
        if (!portable_ && !recovery_other_ && (!Named::open_store(store, false) || !store.current(preset_generation_) ||
            store.path(selected_preset()) != source.path)) return set_status(tr(Named::changed), true);
        if (!source.matches(source.base)) return set_status(tr(backup_changed), true);
        auto next = merged_keys();
        SettingsPins::Guard apps;
        bool selected = false;
        for (size_t i = 0; i < key_marks_.size(); ++i) if (key_marks_[i]) {
            if (!changed_key(i)) return set_status(tr(keys_changed), true);
            selected = true;
            int other = next.conflict(i, Keys::parse(next.keys[i]));
            if (other >= 0) return set_status(tr("Shortcut already used by") + ": " + tr(Keys::definitions[other].label), true);
            auto &def = Keys::definitions[i];
            if (def.action == Keys::Action::Launch) {
                if (missing_key_app(i)) return set_status(tr("Unavailable"), true);
                auto &id = next.apps[def.index];
                apps.entries.emplace(id, key_apps_.entries.at(id));
            }
        }
        if (!selected) return;
        if (!key_base_.matches()) {
            reset_key_preview();
            return set_status(tr(keys_changed), true);
        }
        if (auto id = apps.changed(); !id.empty()) return set_status(tr("Shortcut or application changed. Review and retry.") + " " + id, true);
        submit_keys(std::move(next), key_base_, false, &apps);
    }
    std::shared_ptr<ListBox> shortcut_list_{std::make_shared<ListBox>()}, shortcut_apps_{std::make_shared<ListBox>()};
    std::shared_ptr<TextBox> shortcut_text_{std::make_shared<TextBox>()};
    uint64_t shortcut_token_{};
    TimerId shortcut_timer_{};

    void show_shortcut_apps() {
        int row = shortcut_list_->selected();
        bool launch = row >= 0 && size_t(row) < shortcuts_.keys.size() &&
                      Keys::definitions[row].action == Keys::Action::Launch;
        shortcut_apps_->set_enabled(launch);
        std::vector<ListEntry> entries;
        int selected = -1;
        if (launch) {
            auto &id = shortcuts_.apps[Keys::definitions[row].index];
            for (const auto &app : catalog_) {
                if (app.id == id) selected = int(entries.size());
                entries.push_back({app.name, app.id, {}});
            }
        } else entries.push_back({tr("Select a launch action to choose an application."), {}, {}});
        shortcut_apps_->set_entries(std::move(entries));
        shortcut_apps_->set_selected(selected);
    }

    void select_shortcut(int row) {
        if (row < 0 || size_t(row) >= shortcuts_.keys.size()) return;
        shortcut_text_->set_text(shortcuts_.keys[row]);
        show_shortcut_apps();
    }

    void read_shortcuts() {
        if (!shortcut_draft_) {
            shortcut_base_ = {};
            shortcut_readable_ = shortcut_base_.capture();
        }
        shortcuts_ = shortcut_draft_ ? shortcut_draft_->desired : shortcut_base_.profile;
        int row = std::max(0, shortcut_list_->selected());
        std::vector<ListEntry> entries;
        for (auto &def : Keys::definitions) {
            auto label = tr(def.label);
            if (def.action == Keys::Action::Launch) label += " · " + shortcuts_.apps[def.index];
            entries.push_back({label, shortcuts_.keys[entries.size()], {}});
        }
        shortcut_list_->set_entries(std::move(entries), true);
        shortcut_list_->set_selected(row);
        select_shortcut(row);
        if (!shortcut_readable_ && !session_system_only()) set_status(tr("Shortcut profile unreadable. Restore defaults to repair it."), true);
    }

    void shortcut_reply(Keys::Reply reply) {
        if (shortcut_timer_) Application::instance()->cancel_timer(shortcut_timer_);
        shortcut_timer_ = 0;
        auto token = shortcut_token_;
        shortcut_token_ = 0;
        if (transaction_ && (transaction_->phase == Phase::Shortcuts || transaction_->phase == Phase::RestoreKeys)) {
            transaction_->keys_reply = reply;
            transaction_->keys_token = token;
            return transaction_->resume(Phase::Committing);
        }
        bool accepted = reply == Keys::Reply::Saved || reply == Keys::Reply::Unsynced;
        bool published = (accepted || reply == Keys::Reply::Waiting) && token &&
                         Keys::load().revision == std::to_string(token);
        bool uncertain = reply == Keys::Reply::Waiting || (accepted && !published) || reply == Keys::Reply::Unsynced;
        bool ok = !key_history_ || key_history_->finish(published, uncertain);
        key_history_.reset();
        if (published || reply == Keys::Reply::Changed || reply == Keys::Reply::Waiting || accepted) reset_key_preview();
        else show_key_preview();
        if (active_tab_ == presets_tab_) refresh_history();
        if (!ok) return set_status(tr(SettingsHistory::unavailable), true);
        if (accepted && !published) return set_status(tr(keys_changed), true);
        if (reply == Keys::Reply::Busy) return set_status(tr("X11 shortcut unavailable. Previous bindings kept."), true);
        if (reply == Keys::Reply::Failed) return set_status(tr("Could not save shortcuts."), true);
        read_shortcuts();
        if (reply == Keys::Reply::Changed) return set_status(tr("Shortcuts changed elsewhere. Review and retry."), true);
        if (reply == Keys::Reply::Waiting) return set_status(tr("No desktop confirmation. Check the saved shortcuts."), true);
        if (reply == Keys::Reply::Unsynced) return set_status(tr("Shortcuts active but disk sync failed."), true);
        set_status(tr("Shortcuts saved and active."));
    }

    void write_shortcut(bool reset) {
        if (shortcut_timer_ || saving_ || recovering()) return;
        if (session_system_only()) return set_status(tr("Profile protected"), true);
        auto next = reset ? Keys::Profile{} : shortcuts_;
        const SzpontDesktop::XdgApp *selected_app = nullptr;
        if (!reset) {
            int row = shortcut_list_->selected();
            if (row < 0 || size_t(row) >= next.keys.size()) return;
            auto &def = Keys::definitions[row];
            auto text = trim(shortcut_text_->text());
            auto chord = Keys::parse(text);
            if (!chord.key) return set_status(tr("Use Ctrl, Alt or Super plus a key, e.g. Ctrl+Shift+F2."), true);
            int other = next.conflict(row, chord);
            if (other >= 0) return set_status(tr("Shortcut already used by") + ": " + tr(Keys::definitions[other].label), true);
            next.keys[row] = text;
            int app = shortcut_apps_->selected();
            if (def.action == Keys::Action::Launch) {
                if (app < 0 || size_t(app) >= catalog_.size()) return set_status(tr("Unavailable"), true);
                selected_app = &catalog_[app];
                next.apps[def.index] = selected_app->id;
            }
        }
        if (!shortcut_base_.matches()) return set_status(tr(keys_changed), true);
        if (!shortcut_readable_) {
            // Only an explicit repair can replace an undecodable profile.
            if (!reset) return set_status(tr(keys_changed), true);
            return submit_keys(std::move(next), shortcut_base_, true);
        }
        SettingsDraft::Shortcuts edit{shortcut_base_, std::move(next), {}};
        if (shortcut_draft_) edit.apps = shortcut_draft_->apps;
        SettingsPins::Preview menu;
        if (reset || selected_app) menu.scan();
        if (selected_app) {
            auto app = XdgRegistry::find_by_id(menu.menu, selected_app->id);
            if (!app || app->id != selected_app->id || app->desktop_file != selected_app->desktop_file ||
                app->exec != selected_app->exec || app->try_exec != selected_app->try_exec ||
                app->path != selected_app->path || app->terminal != selected_app->terminal)
                return set_status(tr("Shortcut or application changed. Review and retry."), true);
        }
        if (!edit.bind(menu.available) || !edit.current()) return set_status(tr("Shortcut or application changed. Review and retry."), true);
        if (edit.dirty()) shortcut_draft_ = std::move(edit);
        else shortcut_draft_.reset();
        read_shortcuts();
        mark_dirty(false);
        set_status(tr(shortcut_draft_ ? "Fields copied to draft. Review changes before applying." : "Changes reverted."));
    }

    void submit_keys(Keys::Profile next, const Bindings::Snapshot &base, bool repair = false,
                     const SettingsPins::Guard *import_apps = nullptr) {
        uint64_t token{};
        auto *owner = static_cast<X11WindowData *>(window_.backend_handle());
        if (!owner || getentropy(&token, sizeof(token)) || !token) return set_status(tr("Could not save shortcuts."), true);
        next.base = base.profile.revision;
        next.revision = std::to_string(token);
        if (!repair) {
            // The desktop owns publication. Keep the old bindings private until
            // the matching X11 reply and account revision confirm the change.
            SettingsPresets::Draft prior{saved_region_, displayed_app_, saved_terminal_}, checked;
            SettingsHistory::Local local;
            local.shell = prior.term.shell;
            if (!SettingsTransfer::artwork(prior.look.wallpaper)) local.wallpaper = prior.look.wallpaper;
            auto bytes = SettingsTransfer::encode(prior, {}, {}, {}, {}, {}, false, {}, {}, {}, {}, {}, {}, {}, {}, base.profile);
            auto history = std::make_unique<SettingsHistory::Store>();
            if (SettingsTransfer::decode(bytes, prior, checked) || !history->stage(local, bytes, nullptr, nullptr, nullptr, &base) ||
                !history->ready() || !base.matches()) {
                history->finish(false);
                return set_status(tr("Cannot create a verified restore point. Settings not saved."), true);
            }
            if (import_apps) {
                auto reviewed = recovery_other_ ? &reviewed_import_ : nullptr;
                if (!history->stage_import({base.profile, next}, reviewed)) {
                    history->finish(false);
                    refresh_history();
                    return set_status(tr(import_log_.base.filesystem ? "Interrupted shortcut import. Review keyboard shortcuts below." :
                                         SettingsHistory::unavailable), true);
                }
                auto changed = import_apps->changed();
                if (!changed.empty() || !base.matches() || (!reviewed && !preset_file_.matches(preset_file_.base))) {
                    history->finish(false);
                    refresh_history();
                    reset_key_preview();
                    return set_status(!changed.empty() ? tr("Shortcut or application changed. Review and retry.") + " " + changed :
                                      tr(base.matches() ? backup_changed : keys_changed), true);
                }
            }
            key_history_ = std::move(history);
        }
        send_keys(next, token, owner);
    }

    void send_keys(const Keys::Profile &next, uint64_t token, X11WindowData *owner) {
        // The WM reads the account-owned proposal, never settings supplied by X clients.
        if (Keys::save(next, true) != Keys::Reply::Saved) return shortcut_reply(Keys::Reply::Failed);
        auto &backend = X11Backend::instance();
        XEvent request{};
        auto &msg = request.xclient;
        msg.type = ClientMessage;
        msg.window = backend.root_window();
        msg.message_type = XInternAtom(backend.display(), Keys::message, False);
        msg.format = 32;
        msg.data.l[0] = owner->x_win;
        msg.data.l[1] = uint32_t(token);
        msg.data.l[2] = token >> 32;
        backend.set_raw_event_filter([this, atom = msg.message_type, target = owner->x_win](const void *native) {
            const auto &event = *static_cast<const XEvent *>(native);
            if (event.type != ClientMessage || event.xclient.message_type != atom || event.xclient.window != target ||
                event.xclient.format != 32) return false;
            auto &data = event.xclient.data.l;
            if (shortcut_token_ && shortcut_token_ == (uint32_t(data[1]) | (uint64_t(uint32_t(data[2])) << 32)))
                shortcut_reply(Keys::Reply(data[3]));
            return true;
        });
        if (!XSendEvent(backend.display(), msg.window, False, SubstructureRedirectMask, &request))
            return shortcut_reply(Keys::Reply::Failed);
        XFlush(backend.display());
        shortcut_token_ = token;
        shortcut_timer_ = Application::instance()->set_timeout(5000, [this] { shortcut_reply(Keys::Reply::Waiting); });
        if (!transaction_) show_key_preview();
    }

    std::shared_ptr<SectionCard> shortcut_card() {
        auto card = std::make_shared<SectionCard>("Keyboard shortcuts", "Stage shortcuts, then use Apply to activate them.");
        shortcut_list_->on_selected.connect([this](int row) { select_shortcut(row); });
        card->add_full_widget(shortcut_list_, 180);
        card->add_row("Shortcut", "Alt+Tab, Ctrl+Shift+F2, Super+Left", shortcut_text_);
        card->add_full_widget(shortcut_apps_, 110);
        auto save = button("Stage shortcut"), reset = button("Restore shortcuts");
        save->on_click.connect([this] { write_shortcut(false); });
        reset->on_click.connect([this] {
            mode_dialog_->present(tr("Restore shortcuts"), tr("Reset all keys and launch applications?"),
                                  tr("Restore"), [this] { write_shortcut(true); });
        });
        card->add_full_widget(save, 36);
        card->add_full_widget(reset, 36);
        return card;
    }

    static std::string rule_key(const SzpontDesktop::XdgApp &app) {
        return Rules::valid_id(app.startup_class) ? app.startup_class : app.id;
    }

    std::string selected_rule() const {
        int i = rule_apps_->selected();
        return i >= 0 && size_t(i) < rule_ids_.size() ? rule_ids_[i] : std::string{};
    }

    void sync_rule() {
        auto id = selected_rule();
        auto value = rule_edit_.changes.count(id) ? rule_edit_.changes.at(id) : Rules::get(live_rules_.values, id);
        rule_targets_->set_selected(id.empty() ? -1 : int(value));
        keep_rule_->set_enabled(live_rules_.conflicts.count(id) && !rule_edit_.changes.count(id));
        export_rule_->set_enabled(live_rules_.values.count(id));
        export_rule_->set_checked(!skipped_rules_.count(id), false);
    }

    void show_rules() {
        auto selected = selected_rule();
        std::map<std::string, std::string> apps;
        for (const auto &app : catalog_) {
            auto id = rule_key(app);
            if (Rules::valid_id(id)) apps[id] = app.name;
        }
        for (const auto &[id, value] : live_rules_.values) apps.try_emplace(id);
        for (const auto &[id, value] : live_rules_.conflicts) apps.try_emplace(id);
        for (const auto &[id, value] : rule_edit_.changes) apps.try_emplace(id);
        std::vector<ListEntry> rows, targets;
        int index = 0;
        rule_ids_.clear();
        if (live_rules_.directory.empty()) rows.push_back({tr(rule_error), {}, {}});
        else for (const auto &[id, name] : apps) {
            if (id == selected) index = int(rows.size());
            rule_ids_.push_back(id);
            auto now = Rules::get(live_rules_.values, id);
            auto detail = rule_label(now);
            if (live_rules_.conflicts.count(id)) detail += " · " + tr("Pending window manager choice") + ": " +
                                                         rule_label(live_rules_.conflicts.at(id));
            if (rule_edit_.changes.count(id)) detail += " → " + rule_label(rule_edit_.changes.at(id));
            rows.push_back({(name.empty() ? tr("Unavailable") : name) + " · " + id, detail, {}});
        }
        for (unsigned n = 0; n <= Rules::count; ++n) targets.push_back({rule_label(n), {}, {}});
        rule_apps_->set_entries(std::move(rows), true);
        rule_apps_->set_selected(index);
        rule_targets_->set_entries(std::move(targets));
        sync_rule();
    }

    void refresh_rules() {
        rule_names_.load();
        if (!PlacementStore::read_rules(live_rules_) || (!rule_edit_.changes.empty() &&
            live_rules_.directory != rule_edit_.base.directory)) live_rules_ = {};
        show_rules();
    }

    std::shared_ptr<SectionCard> rule_card() {
        auto card = std::make_shared<SectionCard>("Workspace rules", "Choose an app and a workspace for new windows. Missing apps keep their rules.");
        rule_apps_->on_selected.connect([this](int) { sync_rule(); });
        auto assign = button("Stage assignment");
        assign->on_click.connect([this] {
            auto id = selected_rule();
            int target = rule_targets_->selected();
            if (id.empty() || target < 0 || target > int(Rules::count)) return;
            if (live_rules_.conflicts.count(id) && unsigned(target) != live_rules_.conflicts.at(id) &&
                unsigned(target) != Rules::get(live_rules_.values, id))
                return set_status(tr("Stage the pending choice or keep the saved rule first."), true);
            rule_edit_.set(live_rules_, id, target);
            show_rules();
            mark_dirty(false);
        });
        export_rule_->on_toggled.connect([this](bool enabled) {
            auto id = selected_rule();
            if (enabled) skipped_rules_.erase(id);
            else if (!id.empty()) skipped_rules_[id] = true;
        });
        auto refresh = button("Refresh");
        refresh->on_click.connect([this] { refresh_rules(); refresh_catalog(); });
        keep_rule_ = button("Keep saved rule");
        keep_rule_->set_enabled(false);
        keep_rule_->on_click.connect([this] {
            auto id = selected_rule();
            if (!live_rules_.conflicts.count(id)) return;
            mode_dialog_->present(tr("Keep saved rule"), id + " · " + tr("Discard the pending window manager choice?") +
                " " + rule_label(live_rules_.conflicts.at(id)), tr("Keep saved rule"), [this, id, seen = live_rules_] {
                if (!PlacementStore::keep_saved_rule(seen, id)) set_status(tr(rule_error), true);
                refresh_rules();
            });
        });
        card->add_full_widget(rule_apps_, 190);
        card->add_row("Export selected rule", "Saved assignments only", export_rule_);
        card->add_full_widget(rule_targets_, 174);
        card->add_full_widget(dir_actions({assign, refresh}), 38);
        card->add_row("Pending window manager choice", "Stage the pending choice or keep the saved rule first.", keep_rule_);
        return card;
    }

    void sync_rule_import() {
        int index = rule_imports_->selected();
        auto id = index >= 0 && size_t(index) < preview_ids_.size() ? preview_ids_[index] : std::string{};
        include_rule_->set_enabled(backup_rules_ && !id.empty() && !rule_edit_.changes.count(id) && !preview_rules_.conflicts.count(id) &&
            Rules::get(preview_rules_.values, id) != Rules::get(*backup_rules_, id));
        include_rule_->set_checked(selected_rules_.count(id), false);
    }

    void preview_assignments(std::vector<ListEntry> &changes) {
        int index = rule_imports_->selected();
        preview_ids_.clear();
        std::vector<ListEntry> rows;
        if (backup_rules_ && preview_rules_.directory.empty()) rows.push_back({tr(rule_error), {}, {}});
        else if (backup_rules_) for (const auto &[id, target] : *backup_rules_) {
            auto app = std::find_if(pin_preview_.menu.begin(), pin_preview_.menu.end(), [&](const auto &a) {
                return rule_key(a) == id || a.id == id;
            });
            auto label = (app == pin_preview_.menu.end() ? tr("Unavailable") : app->name) + " · " + id;
            auto detail = rule_label(Rules::get(preview_rules_.values, id)) + " → " + rule_label(target);
            if (rule_edit_.changes.count(id)) detail = tr("Staged");
            if (preview_rules_.conflicts.count(id)) detail = tr("Pending window manager choice");
            if (selected_rules_.count(id)) {
                changes.push_back({label, detail, {}});
                label = "✓ " + label;
            }
            preview_ids_.push_back(id);
            rows.push_back({label, detail, {}});
        }
        if (rows.empty()) rows.push_back({tr("No workspace rules in backup."), {}, {}});
        rule_imports_->set_entries(std::move(rows), true);
        rule_imports_->set_selected(std::max(index, 0));
        sync_rule_import();
    }
    struct BookmarkImport {
        Places::Plan plan;
        ImportField guard;
    };
    std::optional<BookmarkImport> bookmark_draft_;
    Places::Section backup_bookmarks_;
    Places::Plan bookmark_plan_;
    bool bookmarks_readable_{};
    static constexpr auto bookmark_error = "Bookmarks or folders changed or unavailable. Revert staged bookmarks and import again.";
    std::shared_ptr<Switch> export_bookmarks_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> include_bookmarks_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> replace_bookmarks_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> include_place_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> bookmark_list_{std::make_shared<ListBox>()};

    void read_bookmarks() {
        bookmark_plan_ = {};
        auto map = backup_bookmarks_ ? bookmark_mapping(dirs_path_, selector_path_) : Places::Mapping{};
        bookmarks_readable_ = backup_bookmarks_ && !map.home.empty() && bookmark_plan_.preview(*backup_bookmarks_, map);
        include_bookmarks_->set_checked(false, false);
        replace_bookmarks_->set_checked(false, false);
        bookmark_list_->set_selected(-1, false);
    }

    Places::Row *selected_place() {
        auto index = bookmark_list_->selected();
        return index >= 0 && size_t(index) < bookmark_plan_.rows.size() ? &bookmark_plan_.rows[index] : nullptr;
    }

    void sync_place() {
        auto row = selected_place();
        include_place_->set_enabled(!bookmark_draft_ && row && row->target.identity.filesystem);
        include_place_->set_checked(row && row->selected, false);
    }

    void preview_bookmarks(std::vector<ListEntry> &changes) {
        std::vector<ListEntry> rows;
        auto index = bookmark_list_->selected();
        bool enabled = bookmarks_readable_ && !bookmark_draft_;
        replace_bookmarks_->set_enabled(enabled);
        bookmark_plan_.replace = replace_bookmarks_->is_checked();
        if (!enabled) rows.push_back({tr(bookmark_draft_ ? "Staged" : backup_bookmarks_ ? bookmark_error :
                                                "No directory bookmarks in backup."), {}, {}});
        else for (const auto &row : bookmark_plan_.rows) {
            auto status = !row.target.identity.filesystem ? "Unavailable" : row.conflict ? "Bookmark conflict" :
                          row.duplicate ? "Already bookmarked" : "Available";
            rows.push_back({tr(row.selected ? "Included" : "Excluded") + " · " + tr(status) + " · " + row.source.name,
                            row.source.location + " → " + (row.target.path.empty() ? "—" : row.target.path), {}});
        }
        auto result = bookmark_plan_.result();
        if (rows.empty()) rows.push_back({tr("Empty bookmark list"), {}, {}});
        if (result.size() > Places::DB::limit) {
            rows.push_back({tr("Too many bookmarks. Exclude some entries."), {}, {}});
            enabled = false;
        }
        bookmark_list_->set_entries(std::move(rows));
        bookmark_list_->set_selected(index < 0 ? 0 : index, false);
        sync_place();
        enabled = enabled && result != bookmark_plan_.base.entries && (!result.empty() || bookmark_plan_.rows.empty());
        include_bookmarks_->set_enabled(enabled);
        if (!enabled) include_bookmarks_->set_checked(false, false);
        if (include_bookmarks_->is_checked()) changes.push_back({tr("Directory bookmarks"),
            tr(bookmark_plan_.replace ? "Replace bookmarks" : "Merge bookmarks") + ": " +
            std::to_string(bookmark_plan_.base.entries.size()) + " → " + std::to_string(result.size()), {}});
    }
    struct WorkspaceImport {
        Desks::Snapshot base;
        Desks::Values desired;
        ImportField guard;
    };
    std::optional<WorkspaceImport> workspace_draft_;
    Desks::Section backup_workspaces_;
    Desks::Snapshot workspace_base_;
    bool workspace_readable_{};
    std::shared_ptr<Switch> export_workspaces_{std::make_shared<Switch>("", true)};
    std::array<std::shared_ptr<Switch>, Desks::count + 1> workspace_fields_;
    static constexpr auto workspace_error = "Workspace profile changed or unavailable. Reopen the backup.";

    static std::string workspace_label(unsigned i) {
        return i == Desks::count ? tr("Startup workspace (next session)") : tr("Workspace") + " " + std::to_string(i + 1);
    }

    static std::string workspace_key(unsigned i) { return "workspaces-v1:" + std::to_string(i); }

    std::string workspace_detail(unsigned i) const {
        if (workspace_draft_) return tr("Staged") + ": " + workspace_draft_->desired.field(i);
        if (!backup_workspaces_) return tr("No workspace preferences in backup.");
        if (!workspace_readable_) return tr(workspace_error);
        return workspace_base_.values().field(i) + " → " + backup_workspaces_->field(i);
    }
    struct EditorImport {
        EditorTransfer::Snapshot base;
        EditorTransfer::Values desired;
        ImportField guard;
    };
    std::optional<EditorImport> editor_draft_;
    EditorTransfer::Section backup_editor_;
    EditorTransfer::Snapshot editor_base_, interrupted_editor_;
    bool editor_readable_{};
    std::shared_ptr<Switch> export_editor_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> save_editor_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> include_editor_{std::make_shared<Switch>("", false)};
    static constexpr auto editor_error = "SzpontEdit defaults changed or unavailable. Check SzpontEdit and retry.";

    static std::string editor_label(const EditorTransfer::Values &v) {
        static constexpr const char *encodings[] = {"UTF-8", "UTF-8 BOM", "UTF-16 LE", "UTF-16 BE", "Windows-1250", "ISO-8859-2"};
        int delay = SzpontEdit::EditorPreferences::delays[v[4] - '0'];
        return tr(v[0] == '1' ? "Wrap" : "No wrap") + " · " + tr(v[1] == '1' ? "Line numbers" : "No line numbers") +
               " · " + encodings[v[2] - '0'] + " · " + (v[3] == 'L' ? "LF" : v[3] == 'W' ? "CRLF" : "CR") +
               " · " + tr("Autosave") + ": " + (delay ? std::to_string(delay) + " s" : tr("Off"));
    }

    struct ViewerImport {
        ViewerTransfer::Profile base;
        ViewerTransfer::Values desired;
        ImportField guard;
    };
    std::optional<ViewerImport> viewer_draft_;
    ViewerTransfer::Section backup_viewer_;
    ViewerTransfer::Profile viewer_base_;
    bool viewer_readable_{};
    std::shared_ptr<Switch> export_viewer_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> save_viewer_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> include_viewer_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Label> viewer_summary_{std::make_shared<Label>()};
    static constexpr auto viewer_error = "SzpontView defaults changed or unavailable. Check SzpontView and retry.";

    static std::string viewer_label(const ViewerTransfer::Values &p) {
        char zoom[32];
        snprintf(zoom, sizeof zoom, "%.9g%%", double(p.zoom) * 100);
        return (p.fit ? tr("Fit image") : std::string(zoom)) + " · " + std::to_string(p.seconds) + " s · " +
               tr(p.forward ? "Forward" : "Reverse") + " · " + tr(p.loop ? "Loop on" : "Loop off");
    }
    void preview_preferences(EditorTransfer::Section editor, ViewerTransfer::Section viewer) {
        backup_editor_ = std::move(editor);
        backup_viewer_ = std::move(viewer);
        editor_readable_ = backup_editor_ && EditorTransfer::capture(editor_base_);
        viewer_readable_ = backup_viewer_ && ViewerTransfer::capture(viewer_base_);
        include_editor_->set_checked(false, false);
        include_viewer_->set_checked(false, false);
    }
    std::optional<SettingsHistory::Local> history_local_;
    FileSnapshot history_desktop_;
    TerminalChoice history_emulator_;
    std::shared_ptr<Switch> include_emulator_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> history_list_{std::make_shared<ListBox>()};
    std::shared_ptr<Switch> named_history_{std::make_shared<Switch>("", false)};
    std::shared_ptr<TextBox> configuration_name_{std::make_shared<TextBox>()};
    std::shared_ptr<Button> rename_configuration_, save_configuration_;
    std::vector<SettingsHistory::Entry> history_entries_;
    using PointExport = SettingsHistory::Export;
    std::optional<PointExport> point_export_;
    std::shared_ptr<ListBox> point_parts_{std::make_shared<ListBox>()};
    std::shared_ptr<Switch> point_include_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Button> save_point_;
    std::map<size_t, ImportField> imported_fields_;
    std::map<std::string, ImportField> imported_apps_;
    static constexpr auto folder_error = "Folder unavailable or replaced. Choose a writable folder again.";
    struct FolderRow {
        FolderTarget target;
        bool selected{};
    };
    std::optional<FoldersTransfer::Locations> backup_dirs_;
    std::array<FolderRow, DirCount> folder_rows_{};
    FileSnapshot folder_profile_, folder_selector_;
    struct FolderImport {
        FolderTarget target;
        ImportField field;
        file_version_t selector;
    };
    std::map<int, FolderImport> imported_dirs_;
    std::shared_ptr<Switch> export_dirs_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> include_dir_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> folder_comparison_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> map_folder_;
    std::optional<SettingsTransfer::Screen::Layout> backup_screen_;
    std::optional<SettingsPresets::PresetDisplay> named_screen_;
    std::optional<DisplayMode> preset_capture_;
    std::shared_ptr<Switch> save_screen_{std::make_shared<Switch>("", false)};
    FileSnapshot screen_profile_;
    struct ScreenImport {
        ImportField field;
        DisplayMode current, target;
        bool named{};
        struct Route { DisplayMode current, target; };
        std::vector<Route> others{};
        bool portable{};

        bool available(const std::vector<DisplayMode> &modes) const {
            auto valid = [&](const DisplayMode &old, const DisplayMode &next) {
                return std::any_of(modes.begin(), modes.end(), [&](auto &m) { return m.current && same_mode(m, old); }) &&
                       std::any_of(modes.begin(), modes.end(), [&](auto &m) { return same_mode(m, next); });
            };
            return valid(current, target) && std::all_of(others.begin(), others.end(), [&](auto &r) {
                return valid(r.current, r.target);
            });
        }
    };
    std::vector<std::string> assignments_, local_outputs_;
    std::shared_ptr<ListBox> screen_targets_{std::make_shared<ListBox>()};
    std::optional<ScreenImport> reviewed_screen_;
    std::optional<ScreenImport> imported_screen_;
    std::map<std::string, ScreenImport> interrupted_screens_;

    enum class LiveAction { None, Layout, Repeat, Speed, Threshold, Display, Terminal, Regional, Activate };
    struct EffectiveRow {
        std::string name, saved, live, draft, status;
        LiveAction action{LiveAction::None};
        std::optional<ScreenImport> screen{};
        std::string inherited{}, previous{}, desktop{};
    };
    int effective_tab_{-1};
    std::shared_ptr<ListBox> effective_list_{std::make_shared<ListBox>()};
    std::shared_ptr<SectionCard> effective_card_;
    std::vector<EffectiveRow> effective_rows_;
    size_t effective_core_{};
    std::string effective_selection_;
    const session_settings_t inherited_region_{session_settings(1)};
    std::string effective_account_;
    EffectiveSession::Keyboard observed_keyboard_;
    file_version_t observed_region_{};
    session_settings_t observed_settings_{};
    EffectiveSession::Desktop desktop_;
    std::optional<SzpontSession::ActiveProfile> observed_activation_;
    uint64_t observed_epoch_{};
    bool historical_report_{};
    file_version_t observed_directory_{};
    std::shared_ptr<SectionCard> restore_active_card_;
    std::array<std::shared_ptr<Switch>, PROFILE_COUNT> restore_active_fields_;
    static constexpr unsigned active_bits_[PROFILE_COUNT] = {
        SESSION_LANG, SESSION_LAYOUT, SESSION_ZONE, SESSION_REPEAT, SESSION_DELAY, SESSION_RATE,
        SESSION_ACCEL, SESSION_THRESHOLD, SESSION_DPMS
    };
    struct PendingActivation {
        file_version_t parent, version;
        std::optional<SzpontSession::ActiveProfile> prior;
        uint64_t owner_epoch;
        std::string message;
        int polls{5};
    };
    std::optional<PendingActivation> activation_wait_;

    static std::string activation_status(SzpontSession::Activation result) {
        using Result = SzpontSession::Activation;
        switch (result) {
        case Result::Applied: return tr("Profile active on desktop. Open apps may need a restart.");
        case Result::NoDPMS: return tr("Desktop profile active except for screen power (DPMS unavailable).");
        case Result::Rejected: return tr("Desktop rejected the saved profile.");
        case Result::Restored: return tr("Activation failed. Desktop restored previous settings.");
        case Result::RestoreFailed: return tr("Desktop rollback failed. Active settings unknown.");
        }
        return tr("Unavailable");
    }

    void await_activation(file_version_t parent, file_version_t version,
                          std::optional<SzpontSession::ActiveProfile> prior = {}) {
        activation_wait_ = PendingActivation{parent, version, prior, desktop_.epoch(), tr("Saved. Waiting for desktop confirmation…")};
        restore_active_card_->set_visible(false);
        set_status(activation_wait_->message);
    }

    void check_activation() {
        if (!activation_wait_) return;
        auto &wait = *activation_wait_;
        const bool show_result = status_ == wait.message; // preserve newer warnings while still checking the desktop
        EffectiveSession::Profile profile;
        if (profile.read(ProfileIO::profile_directory(), XdgRegistry::defaults_path(), false)) {
            if (!session_same_object(&wait.parent, &profile.file.parent) ||
                !session_same_version(&wait.version, &profile.file.base)) {
                activation_wait_.reset();
                if (show_result) set_status(tr("Settings changed. Refresh and try again."), true);
                return;
            }
            auto report = desktop_.read(wait.parent);
            if (!desktop_.same_account() || (wait.prior && (wait.owner_epoch != desktop_.epoch() ||
                (report && !EffectiveSession::same_desktop(*report, *wait.prior))))) {
                activation_wait_.reset();
                if (show_result) set_status(tr("Saved. Desktop activation unconfirmed. Check Active session."), true);
                return;
            }
            if (report && (!wait.prior || EffectiveSession::newer(report->sequence, wait.prior->sequence)) && report->matches(wait.parent, wait.version) &&
                (!report->applied() || !session_difference(&report->values, &profile.values))) {
                activation_wait_.reset();
                if (report->applied()) apply_language(report->values);
                if (show_result) set_status(activation_status(report->result), !report->applied());
                return;
            }
        }
        if (!--wait.polls) {
            activation_wait_.reset();
            if (show_result) set_status(tr("Saved. Desktop activation unconfirmed. Check Active session."), true);
        }
    }

    void build_effective_tab() {
        effective_tab_ = int(pages_.size());
        auto page = std::make_shared<TabPage>("EffectivePage");
        effective_card_ = std::make_shared<SectionCard>("Active session", "Reapply uses the saved value only. Review opens the draft.");
        effective_list_->on_selected.connect([this](int i) { select_effective(i); });
        effective_card_->add_full_widget(effective_list_, 246);
        restore_active_card_ = std::make_shared<SectionCard>("Restore active settings", "Saved → Desktop. Only selected values will be saved to this account.");
        auto fields = SettingsPresets::Draft{pending_region_, displayed_app_, saved_terminal_}.fields();
        for (int i = 0; i < PROFILE_COUNT; ++i) {
            auto &toggle = restore_active_fields_[i];
            toggle = std::make_shared<Switch>("", false);
            restore_active_card_->add_row(fields[i].label, {}, toggle, 64);
        }
        auto restore = button("Restore selected active values");
        restore->on_click.connect([this] { restore_active(); });
        restore_active_card_->add_full_widget(restore, 38);
        restore_active_card_->set_visible(false);
        page->add_card(restore_active_card_);
        page->add_card(effective_card_);
        pages_.push_back(page);
    }

    void show_active_restore(bool eligible, bool reset) {
        unsigned differences = eligible ? session_difference(&observed_settings_, &observed_activation_->values) : 0;
        restore_active_card_->set_visible(differences != 0);
        if (!differences) return;
        auto fields = [&](const session_settings_t &s) {
            auto values = SettingsPresets::Draft{s, displayed_app_, saved_terminal_}.fields();
            values[PROFILE_POWER].value = power_label(s.dpms_minutes);
            values[PROFILE_REPEAT].value = tr(s.input.repeat ? "On" : "Off");
            return values;
        };
        auto disk = fields(observed_settings_), active = fields(observed_activation_->values), draft = fields(pending_region_);
        unsigned edits = session_difference(&saved_region_, &pending_region_);
        for (int i = 0; i < PROFILE_COUNT; ++i) {
            auto &toggle = restore_active_fields_[i];
            bool changed = differences & active_bits_[i];
            if (reset || !changed) toggle->set_checked(false, false);
            toggle->set_enabled(changed);
            auto unit = i == PROFILE_DELAY ? " ms" : i == PROFILE_RATE ? " Hz" : i == PROFILE_THRESHOLD ? " px" : i == PROFILE_ACCEL ? "×" : "";
            restore_active_card_->set_detail(toggle.get(), disk[i].value + unit + " → " + active[i].value + unit,
                edits & active_bits_[i] ? tr("Draft") + ": " + draft[i].value + unit : "");
        }
    }

    bool current_recovery(const EffectiveSession::Recovery &review) {
        return review.account == SettingsCatalog::environment() && desktop_.current(review.source) &&
               review.owner_epoch == desktop_.epoch();
    }

    void restore_active() {
        if (saving_ || recovering() || pending_mode_ || activation_wait_ || !observed_activation_ ||
            active_tab_ != effective_tab_ || !restore_active_card_->is_visible() ||
            !EffectiveSession::recoverable(*observed_activation_) || mode_dialog_->is_visible()) return;
        EffectiveSession::Recovery review{*observed_activation_, observed_directory_, 0, effective_account_, observed_epoch_};
        auto differences = session_difference(&observed_settings_, &review.source.values);
        for (int i = 0; i < PROFILE_COUNT; ++i)
            if (restore_active_fields_[i]->is_checked()) review.fields |= differences & active_bits_[i];
        if (!review.fields) return set_status(tr("Select at least one changed field."), true);
        mode_dialog_->present(tr("Restore selected active values"), tr("Saved → Desktop. Pending edits stay in the draft."), tr("Apply"),
            [this, review, base = observed_settings_, form = pending_region_] {
                if (saving_ || recovering() || pending_mode_ || migration_busy_ || trial_launching_ || shortcut_timer_ || activation_wait_) return;
                if (session_difference(&form, &pending_region_) || !current_recovery(review))
                    return set_status(tr("Desktop report or account changed. Review Active session again."), true);
                if (!flush_draft()) return;
                invalidate_catalog();
                Transaction::Draft draft{};
                draft.generation = ++generation_;
                draft.session = true;
                draft.active_restore = review;
                draft.saved_region_ = draft.pending_region_ = base;
                EffectiveSession::copy_fields(draft.pending_region_, review.source.values, review.fields);
                draft.form_region = form;
                draft.displays = X11Backend::instance().display_modes();
                start_transaction(std::move(draft), false);
            });
    }

    void select_effective(int i) {
        if (active_tab_ != effective_tab_ || i < 0 || size_t(i) >= effective_rows_.size()) return;
        const auto &row = effective_rows_[i];
        if (i < int(effective_core_) || effective_rows_.size() > effective_core_ + 1) effective_selection_ = row.name;
        apply_btn_->set_enabled(row.action != LiveAction::None);
        std::vector<StorageRow> details{{row.name, row.status}, {"Saved", row.saved}};
        if (!row.desktop.empty()) {
            details.push_back({historical_report_ ? "Last desktop response" : "Desktop", row.desktop});
            if (restore_active_card_->is_visible() && row.saved != row.desktop)
                details.push_back({"Restore active settings", tr("Select the desktop values above to update this account.")});
        }
        if (!row.inherited.empty()) details.push_back({"Inherited", row.inherited});
        details.push_back({"Current", row.live});
        if (!row.previous.empty()) details.push_back({"Changed elsewhere · previous value", row.previous});
        details.push_back({"Draft", row.draft.empty() ? tr("No pending edit") : row.draft});
        if (row.action == LiveAction::Activate) details.push_back({"Reapply", tr("Reapply saved profile")});
        effective_card_->replace_storage(details);
        scroll_->set_content_height(pages_[effective_tab_]->layout_cards(scroll_->viewport_width()));
    }

    void show_effective(const CatalogRequest::Result *catalog, bool failed = false) {
        effective_rows_.resize(effective_core_);
        auto inherited = tr("Inherited"), unavailable = tr("Unavailable");
        auto &rows = effective_rows_;
        if (!catalog) {
            rows.push_back({tr("Default Apps"), "—", "—", {}, failed ? unavailable : tr("Loading applications…")});
        } else {
            const auto &data = catalog->data;
            auto chosen = data.emulator.records.empty() ? std::string{} : data.emulator.records.back();
            auto resolved = data.inherited;
            for (auto &path : data.emulator.records) if (TerminalChoice::available(path)) resolved = path;
            bool valid = data.emulator_readable && TerminalChoice::available(resolved);
            rows.push_back({tr("Default terminal"), !data.emulator_readable ? unavailable : chosen.empty() ? inherited : chosen,
                valid ? resolved : unavailable, !emulator_draft_ ? "" : emulator_draft_->empty() ? inherited : *emulator_draft_,
                !valid || (!chosen.empty() && chosen != resolved) ? tr("Not applied") : tr("Next launch")});
            rows.back().inherited = data.inherited;
            for (auto &mime : XdgRegistry::document_types()) {
                std::string saved;
                auto v = data.versions.find(mime);
                bool ok = v != data.versions.end() && v->second.stored_default(saved);
                auto live = catalog->effective.find(mime);
                auto id = live == catalog->effective.end() || live->second.empty() ? std::string{} : live->second + ".desktop";
                auto draft = app_drafts_.find(mime);
                auto issue = std::find_if(data.issues.begin(), data.issues.end(), [&](const auto &item) { return item.mime == mime; });
                rows.push_back({mime, issue != data.issues.end() ? stored_label(*issue) : saved.empty() ? inherited : saved,
                    id.empty() ? unavailable : id, draft == app_drafts_.end() ? "" : draft->second.empty() ? inherited : draft->second + ".desktop",
                    issue != data.issues.end() ? issue_reason(issue->issue) : !ok || id.empty() || (!saved.empty() && saved != id)
                        ? tr("Not applied") : tr("Next launch")});
            }
        }
        render_effective();
    }

    void render_effective() {
        const auto &rows = effective_rows_;
        std::vector<ListEntry> entries;
        for (auto &row : rows) {
            auto name = row.name;
            if (!row.previous.empty()) name += " • " + tr("Changed elsewhere");
            if (!row.draft.empty()) name += " • " + tr("Draft");
            entries.push_back({name, row.status, {}});
        }
        auto found = std::find_if(rows.begin(), rows.end(), [this](const auto &row) { return row.name == effective_selection_; });
        int selected = found == rows.end() ? (effective_selection_.empty() ? 0 : int(rows.size()) - 1) : int(found - rows.begin());
        effective_list_->set_entries(std::move(entries), true);
        effective_list_->restore_selection(selected);
        select_effective(selected);
    }

    static std::string repeat_text(const EffectiveSession::Controls &c) {
        return tr(c.repeat ? "On" : "Off") + " · " + std::to_string(c.delay_ms) + " ms / " +
               std::to_string(c.interval_ms) + " ms";
    }

    void read_effective(bool polling = false) {
        if (saving_ || pending_mode_ || keyboard_trial_) return;
        auto identity = SettingsCatalog::environment();
        const bool account_changed = identity != effective_account_;
        // Keep the last complete catalog visible while its worker refreshes.
        // Never carry associations across an account or XDG context switch.
        std::vector<EffectiveRow> apps;
        auto &rows = effective_rows_;
        if (polling && identity == effective_account_ && rows.size() > effective_core_)
            apps.assign(rows.begin() + effective_core_, rows.end());
        effective_account_ = identity;
        rows.clear();
        auto unavailable = tr("Unavailable"), active = tr("Active"), mismatch = tr("Not applied");
        bool readable, saved, reset_restore;
        {
            EffectiveSession::Profile profile;
            readable = profile.read(ProfileIO::profile_directory(), XdgRegistry::defaults_path(), false);
            auto report = readable ? desktop_.read(profile.file.parent) : std::nullopt;
            reset_restore = !polling || account_changed || observed_epoch_ != desktop_.epoch() ||
                !report || !observed_activation_ || !restore_active_card_->is_visible() ||
                !EffectiveSession::same_report(*report, *observed_activation_) ||
                !session_same_version(&observed_directory_, &profile.file.parent) ||
                !session_same_version(&observed_region_, &profile.file.base);
            observed_directory_ = profile.file.parent;
            observed_region_ = profile.file.base;
            observed_settings_ = profile.values;
            saved = readable && observed_region_.filesystem;
            observed_activation_ = report;
            observed_epoch_ = desktop_.epoch();
        }
        // Only a fresh X11 read can authorize an action. A previous reply can
        // explain drift but may describe a different revision of session.conf.
        auto report = observed_activation_;
        bool matches = report && report->matches(observed_directory_, observed_region_) &&
            (!report->applied() || !session_difference(&report->values, &observed_settings_));
        bool confirmed = matches && !desktop_.awaiting_retry();
        if (!report && readable) report = desktop_.remembered(observed_directory_);
        historical_report_ = report && !confirmed;
        bool retry = saved && matches && !activation_wait_;
        auto outcome = confirmed ? activation_status(report->result) : historical_report_ ?
            tr("Last response only. Desktop state unconfirmed.") : tr("Desktop activation unconfirmed");
        bool known_desktop = report && report->known;
        show_active_restore(retry && confirmed && EffectiveSession::recoverable(*report), reset_restore);
        auto account = [&](const std::string &value) {
            return !readable ? unavailable : saved ? value : tr("Inherited") + ": " + value;
        };
        auto edit = [](std::string base, std::string local) { return base == local ? std::string{} : local; };
        auto environment = [&](const char *name, const char *disk, const char *base, const char *local, const char *initial,
                               const char *desktop) {
            auto current = getenv(name);
            std::string live = current ? current : unavailable;
            rows.push_back({name, account(disk), tr("This process") + ": " + live, edit(base, local), outcome,
                            retry ? LiveAction::Activate : LiveAction::None});
            rows.back().desktop = desktop ? desktop : unavailable;
            rows.back().inherited = initial;
            if (readable && strcmp(base, disk)) rows.back().previous = base;
        };
        const auto &disk = observed_settings_;
        environment("LANG", disk.lang + 5, saved_region_.lang + 5, pending_region_.lang + 5, inherited_region_.lang + 5,
                    known_desktop ? report->values.lang + 5 : nullptr);
        environment("TZ", disk.zone + 3, saved_region_.zone + 3, pending_region_.zone + 3, inherited_region_.zone + 3,
                    known_desktop ? report->values.zone + 3 : nullptr);
        auto &backend = X11Backend::instance();
        observed_keyboard_.layout = backend.keyboard_layout();
        bool controls = backend.input_controls(observed_keyboard_.controls);
        bool keyboard = controls && !observed_keyboard_.layout.empty();
        auto key = [&](const char *label, LiveAction action, auto format, std::string live) {
            auto value = format(disk), base = format(saved_region_), draft = edit(base, format(pending_region_));
            bool known = action == LiveAction::Layout ? !live.empty() : controls;
            bool allow = keyboard && saved && value != live && draft.empty();
            rows.push_back({tr(label), account(value), known ? live : unavailable, draft,
                !known || !readable ? unavailable : value == live ? active : !draft.empty() ? tr("Apply or discard the pending edit first.") :
                allow ? mismatch : tr("Sign in again"), allow ? action : LiveAction::None});
            rows.back().inherited = format(inherited_region_);
            rows.back().desktop = known_desktop ? format(report->values) : unavailable;
            if (!confirmed || !report->applied()) {
                rows.back().status = outcome;
                rows.back().action = retry ? LiveAction::Activate : LiveAction::None;
            } else if (action == LiveAction::Layout && retry && value == live) {
                rows.back().action = LiveAction::Activate;
            }
            if (readable && base != value) rows.back().previous = base;
        };
        const auto &input = observed_keyboard_.controls;
        key("Keyboard layout", LiveAction::Layout, [](const auto &s) { return std::string(session_layout(&s)); }, observed_keyboard_.layout);
        key("Key repeat", LiveAction::Repeat, [](const auto &s) { return repeat_text(profile_controls(s.input)); }, repeat_text(input));
        auto speed = [](int n, int d) {
            if (d > 0 && n % d == 0) return std::to_string(n / d) + "×";
            return std::to_string(n) + "/" + std::to_string(d) + "×";
        };
        key("Pointer Speed", LiveAction::Speed, [&](const auto &s) { return speed(s.input.acceleration, 1); },
            speed(input.numerator, input.denominator));
        key("Acceleration Threshold", LiveAction::Threshold, [](const auto &s) { return std::to_string(s.input.threshold) + " px"; },
            std::to_string(input.threshold) + " px");

        auto power = known_desktop ? power_label(report->values.dpms_minutes) : unavailable;
        const bool dpms = confirmed && known_desktop && report->result != SzpontSession::Activation::NoDPMS;
        rows.push_back({tr("Screen power") + " · DPMS", account(power_label(disk.dpms_minutes)), dpms ? power : unavailable,
            edit(power_label(saved_region_.dpms_minutes), power_label(pending_region_.dpms_minutes)), outcome,
            retry ? LiveAction::Activate : LiveAction::None});
        rows.back().desktop = power;
        rows.back().inherited = power_label(inherited_region_.dpms_minutes);
        if (readable && saved_region_.dpms_minutes != disk.dpms_minutes)
            rows.back().previous = power_label(saved_region_.dpms_minutes);

        refresh_modes();
        const auto &modes = modes_;
        bool safe = approval_.reviewed.safe;
        if (safe) rows.push_back({tr("Display recovery"), tr("Saved (inactive)"), tr("Safe login"), {},
                                 tr("Safe login paused automatic display selection.")});
        SzpontDesktop::DisplayProfile profile;
        bool captured = profile.capture() == DisplayReply::Kept;
        auto first = rows.size();
        bool draft_shown = false;
        for (auto &mode : modes) {
            if (!mode.current) continue;
            std::string missing;
            auto preferred = captured ? profile.preferred(modes, mode, &missing) : nullptr;
            auto proposal = preferred && !preferred->current ? screen_selection(*preferred) : std::optional<ScreenImport>{};
            const DisplayMode *staged = nullptr;
            if (imported_screen_) {
                if (imported_screen_->target.output == mode.output) staged = &imported_screen_->target;
                for (auto &r : imported_screen_->others) if (r.target.output == mode.output) staged = &r.target;
            }
            draft_shown |= staged != nullptr;
            bool valid = captured && profile.unchanged();
            bool allow = valid && proposal && mode_key_.empty();
            auto topology = tr("Topology") + " " + mode.topology_id;
            rows.push_back({tr("Resolution") + " · " + mode.name, !valid ? unavailable : preferred ? mode_label(*preferred) :
                missing.empty() ? tr("No matching display profile") : missing + " · " + unavailable,
                live_mode(mode) + " · " + topology, staged ? mode_label(*staged) : "", !valid ? unavailable :
                safe ? tr("Safe login paused automatic display selection.") : !preferred ? tr("No matching display profile") :
                preferred->current ? active : !mode_key_.empty() ? tr("Display draft already pending") : mismatch,
                allow ? LiveAction::Display : LiveAction::None, std::move(proposal)});
        }
        if (rows.size() == first || (!draft_shown && imported_screen_))
            rows.push_back({tr("Resolution"), unavailable, unavailable, imported_screen_ ? mode_label(imported_screen_->target) : "", unavailable});

        auto &profiles = TerminalProfiles::instance();
        ProfileRead state;
        auto term = profiles.read(&state);
        observed_terminal_ = term;
        auto fields = [&](const TerminalProfile &p) { return SettingsPresets::Draft{saved_region_, displayed_app_, p}.fields(); };
        auto stored = fields(term), live = fields(profiles.current()), base = fields(saved_terminal_), local = fields(terminal_.draft());
        auto defaults = fields(TerminalProfile{});
        for (size_t i = 0; i < stored.size(); ++i) {
            if (stored[i].section != SettingsPresets::Terminal) continue;
            bool shell = !strcmp(stored[i].label, "Shell (new tabs)");
            bool ok = state == ProfileRead::Loaded || state == ProfileRead::Missing;
            bool differs = stored[i].value != live[i].value;
            bool missing = shell && !shell_available(term.shell);
            rows.push_back({"Szponterm · " + tr(stored[i].label), !ok ? unavailable : state == ProfileRead::Missing ? tr("Inherited") : stored[i].value, live[i].value,
                edit(base[i].value, local[i].value), !ok ? unavailable : missing ? tr("Shell unavailable") : differs ? tr("Restart the application") : shell ? tr("New tabs only") : active,
                ok && differs && !missing && !terminal_dirty() ? LiveAction::Terminal : LiveAction::None});
            rows.back().inherited = defaults[i].value;
            if (ok && stored[i].value != base[i].value) rows.back().previous = base[i].value;
        }
        effective_core_ = rows.size();
        if (apps.empty()) show_effective(nullptr);
        else {
            rows.insert(rows.end(), apps.begin(), apps.end());
            render_effective();
        }
    }

    TerminalProfile observed_terminal_;
    bool checking_terminal_{};
    std::optional<EffectiveSession::Keyboard> keyboard_trial_;
    LiveAction trial_action_{LiveAction::None};
    bool input_keep_{};
    std::chrono::steady_clock::time_point keyboard_deadline_;

    void reapply_effective() {
        int index = effective_list_->selected();
        if (saving_ || pending_mode_ || keyboard_trial_ || mode_dialog_->is_visible() || index < 0 || size_t(index) >= effective_rows_.size()) return;
        const auto &row = effective_rows_[index];
        if (effective_account_ != SettingsCatalog::environment()) return set_status(tr(profile_changed), true);
        if (row.action == LiveAction::Activate) {
            if (activation_wait_ || !observed_activation_) return;
            EffectiveSession::Profile profile;
            if (!profile.read(ProfileIO::profile_directory(), XdgRegistry::defaults_path(), false) ||
                !session_same_version(&observed_directory_, &profile.file.parent) ||
                !observed_activation_->matches(profile.file.parent, profile.file.base) ||
                session_difference(&observed_settings_, &profile.values)) return set_status(tr(profile_changed), true);
            if (!desktop_.current(*observed_activation_) || desktop_.epoch() != observed_epoch_ || !desktop_.retry(*observed_activation_))
                return set_status(tr(profile_changed), true);
            apply_btn_->set_enabled(false);
            return await_activation(profile.file.parent, profile.file.base, observed_activation_);
        }
        if (row.action == LiveAction::Display && row.screen) {
            // A mode-only transaction must not include a pending DPMS edit.
            applying_ = 0;
            return continue_apply(false, &*row.screen);
        }
        if (row.action == LiveAction::Terminal) {
            auto &profiles = TerminalProfiles::instance();
            ProfileRead state;
            if (terminal_dirty() || !(profiles.read(&state) == observed_terminal_) ||
                (state != ProfileRead::Loaded && state != ProfileRead::Missing))
                return set_status(tr(profile_changed), true);
            checking_terminal_ = true;
            profiles.refresh();
            return set_status(tr("Checking terminal profile…"));
        }
        if (row.action == LiveAction::None || row.action == LiveAction::Display) return;
        checking_terminal_ = false;
        invalidate_catalog();
        Transaction::Draft draft{};
        draft.generation = ++generation_;
        draft.form_region = pending_region_;
        draft.saved_region_ = observed_settings_;
        draft.input_version = observed_region_;
        draft.input_action = row.action;
        draft.input_prompt = row.name + ": " + row.live + " → " + row.saved;
        input_keep_ = false;
        start_transaction(std::move(draft), false);
    }

    // Undo only the field we still own. Another X client may have adjusted
    // unrelated controls during the prompt, even if session.conf is unchanged.
    bool restore_input() {
        EffectiveSession::Keyboard now;
        if (!now.read()) return false;
        auto &c = now.controls;
        const auto &before = observed_keyboard_.controls, &trial = keyboard_trial_->controls;
        switch (trial_action_) {
        case LiveAction::Regional:
            if (now.layout != keyboard_trial_->layout && now.layout != observed_keyboard_.layout) return false;
            now.layout = observed_keyboard_.layout;
            if (!EffectiveSession::same_repeat(c, trial) && !EffectiveSession::same_repeat(c, before)) {
                // A map change may reset repeat before installing controls fails.
                if (keyboard_trial_->layout == observed_keyboard_.layout) return false;
            }
            c.repeat = before.repeat;
            c.delay_ms = before.delay_ms;
            c.interval_ms = before.interval_ms;
            break;
        case LiveAction::Layout:
            if (now.layout != keyboard_trial_->layout) return false;
            now.layout = observed_keyboard_.layout;
            break;
        case LiveAction::Repeat:
            if (!EffectiveSession::same_repeat(c, trial)) return false;
            c.repeat = before.repeat;
            c.delay_ms = before.delay_ms;
            c.interval_ms = before.interval_ms;
            break;
        case LiveAction::Speed:
            if (c.numerator != trial.numerator || c.denominator != trial.denominator) return false;
            c.numerator = before.numerator;
            c.denominator = before.denominator;
            break;
        case LiveAction::Threshold:
            if (c.threshold != trial.threshold) return false;
            c.threshold = before.threshold;
            break;
        default: return false;
        }
        return now.install();
    }

    void finish_keyboard(bool keep) {
        if (!keyboard_trial_ || !transaction_) return;
        mode_dialog_->dismiss();
        window_.set_focus_scope(mode_wait_.get());
        input_keep_ = keep && std::chrono::steady_clock::now() < keyboard_deadline_ &&
                      effective_account_ == SettingsCatalog::environment() && keyboard_trial_->matches();
        if (trial_action_ == LiveAction::Regional) {
            // End the temporary X11 change before display preview or disk I/O.
            // Normal publication snapshots the original controls for rollback.
            bool restored = observed_keyboard_.matches() || restore_input();
            keyboard_trial_.reset();
            if (!restored || !input_keep_) {
                input_keep_ = false;
                save_error_ = tr(restored ? "Input restored. Draft not applied." : "Input changed. Check current values.");
            }
        }
        transaction_->resume(input_keep_ ? Phase::Writing : Phase::Undoing);
    }

    const char *apply_keyboard(LiveAction action) {
        EffectiveSession::Profile profile;
        if (active_tab_ != effective_tab_ || pending_mode_ || effective_account_ != SettingsCatalog::environment() ||
            !profile.read(ProfileIO::profile_directory(), XdgRegistry::defaults_path(), true) ||
            !profile.file.base.filesystem || !session_same_version(&profile.file.base, &observed_region_) ||
            session_difference(&profile.values, &observed_settings_) || !observed_keyboard_.matches())
            return "Settings changed. Refresh and try again.";
        auto target = observed_keyboard_;
        unsigned edits = session_difference(&saved_region_, &pending_region_);
        if (action == LiveAction::Layout) {
            if (edits & SESSION_LAYOUT) return "Apply or discard the pending edit first.";
            target.layout = session_layout(&profile.values);
        } else if (action == LiveAction::Speed) {
            if (edits & SESSION_ACCEL) return "Apply or discard the pending edit first.";
            target.controls.numerator = profile.values.input.acceleration;
            target.controls.denominator = 1;
        } else if (action == LiveAction::Threshold) {
            if (edits & SESSION_THRESHOLD) return "Apply or discard the pending edit first.";
            target.controls.threshold = profile.values.input.threshold;
        } else {
            if (edits & (SESSION_REPEAT | SESSION_DELAY | SESSION_RATE)) return "Apply or discard the pending edit first.";
            auto repeat = profile_controls(profile.values.input);
            target.controls.repeat = repeat.repeat;
            target.controls.delay_ms = repeat.delay_ms;
            target.controls.interval_ms = repeat.interval_ms;
        }
        trial_action_ = action;
        keyboard_trial_ = target;
        if (target.install() && session_matches(&profile.file, &profile.file.base)) return nullptr;
        bool restored = observed_keyboard_.matches() || restore_input();
        keyboard_trial_.reset();
        return restored ? "Cannot activate session settings." : "Input changed. Check current values.";
    }

    std::optional<ScreenImport> screen_selection(const DisplayMode &target, bool allow_current = false) const {
        const char *home = getenv("HOME");
        if (!home || (target.current && !allow_current)) return {};
        auto current = std::find_if(modes_.begin(), modes_.end(), [&](const auto &m) {
            return m.current && m.output == target.output;
        });
        FileSnapshot profile;
        profile.path = std::string(home) + "/.szpontos-display";
        if (current == modes_.end() || session_probe_name(profile.path.c_str(), &profile.base)) return {};
        return ScreenImport{{target.key, {}, {}, profile}, *current, target};
    }

    static std::string screen_context(const ScreenImport &screen) {
        const auto &v = screen.field.profile.base;
        return screen.target.monitor_id + '\n' + screen.target.topology_id + '\n' +
               std::to_string(v.filesystem) + ':' + std::to_string(v.inode) + ':' +
               std::to_string(v.generation) + ':' + std::to_string(v.changes);
    }
    std::shared_ptr<Switch> export_screen_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> include_screen_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> screen_comparison_{std::make_shared<ListBox>()};
    SettingsTransfer::Mime::Preview mime_preview_;
    std::map<std::string, SettingsPresets::MimeHandler> reviewed_handlers_;
    SettingsPresets::MimeSelection preset_mime_;
    std::shared_ptr<ListBox> save_types_{std::make_shared<ListBox>()};
    std::shared_ptr<ListBox> preset_apps_{std::make_shared<ListBox>()};
    std::vector<SzpontDesktop::XdgApp> preset_candidates_;
    XdgRegistry::Version preset_candidates_version_;
    std::shared_ptr<Button> preview_types_{button("Preview all preset associations")};
    std::shared_ptr<Button> update_types_{button("Update preset associations")};
    using StartupImports = std::map<std::string, SettingsTransfer::Startup::Guard>;
    StartupImports imported_startup_;
    SettingsTransfer::Startup::Choices backup_startup_;
    std::vector<SettingsTransfer::Startup::Row> startup_rows_;
    std::shared_ptr<ListBox> startup_comparison_{std::make_shared<ListBox>()};
    std::shared_ptr<Switch> export_startup_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> include_startup_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> mime_comparison_{std::make_shared<ListBox>()};
    std::shared_ptr<Switch> export_mime_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> include_mime_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Button> stage_preset_, rename_preset_, delete_preset_;
    FileSnapshot preset_file_;
    uint64_t backup_hash_{};
    file_version_t preset_generation_{};
    std::string compared_draft_, compared_result_;
    SettingsBackup::Comparison comparison_;
    std::shared_ptr<SectionCard> comparison_card_;
    std::shared_ptr<ListBox> overview_{std::make_shared<ListBox>()};
    std::shared_ptr<Switch> conflicts_only_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Button> differences_only_, refresh_comparison_;
    static constexpr auto stale_comparison = "Account changed. Refresh the comparison before loading.";

    SettingsPresets::Draft current_preset() const {
        return {pending_region_, pending_app_, terminal_.draft()};
    }

    std::string selected_preset() const {
        int i = preset_list_->selected();
        return i >= 0 && size_t(i) < preset_names_.size() ? preset_names_[i] : std::string{};
    }

    const char *decode_preset(const std::string &bytes, SettingsPresets::Draft &draft, bool portable = false,
                              XdgRegistry::Choices *mime = nullptr,
                              std::optional<SettingsTransfer::Screen::Layout> *screen = nullptr,
                              std::optional<FoldersTransfer::Locations> *dirs = nullptr,
                              SettingsTransfer::Wallpaper::Snapshot *image = nullptr,
                              SettingsTransfer::Startup::Choices *startup = nullptr,
                              SettingsPins::Preview *preview = nullptr, std::string *shell = nullptr,
                              ViewerTransfer::Section *viewer = nullptr, Desks::Section *workspaces = nullptr,
                              EditorTransfer::Section *editor = nullptr, Places::Section *bookmarks = nullptr,
                              RuleSection *rules = nullptr, Clips::Section *snippets = nullptr,
                              Launcher::Section *queries = nullptr, Searches::Sections *catalogs = nullptr,
                              Bindings::Section *keys = nullptr, Sets::Section *sets = nullptr, Regions::Section *regions = nullptr,
                              Named::Section *named = nullptr, DocPins::Section *documents = nullptr, Calc::Section *calc = nullptr) const {
        if (auto error = portable ? SettingsTransfer::decode(bytes, current_preset(), draft, mime, screen, dirs, image, startup, shell, viewer, workspaces, editor, bookmarks, rules, snippets, queries, catalogs, keys, sets, regions, named, documents, true, calc) : draft.decode(bytes))
            return error;
        if (portable) {
            auto pins = draft.look;
            pins.has_pinned_apps = true;
            SzpontDesktop::DesktopConfig parsed;
            parsed.apply(pins);
            if (pins.pinned_apps.size() > 1024 || join_csv(parsed.pinned_apps) != pins.pinned_apps)
                return SettingsTransfer::invalid;
            if (preview) {
                for (const auto &id : parsed.pinned_apps) preview->rows.push_back({id, id});
                preview->scan();
            }
            return nullptr;
        }
        for (const auto &theme : themes_list_) if (theme.id == draft.look.theme) return nullptr;
        return "This theme could not be loaded.";
    }

public:
    void open_backup(const std::string &path) {
        if (recovering()) { deferred_backup_ = path; return; }
        FileSnapshot file;
        if (!file.capture(path, SettingsTransfer::limit) || !file.base.filesystem)
            return set_status(tr("Backup unreadable or too large."), true);
        preview_backup(std::move(file), {});
    }

private:
    void select_point_part(int i) {
        if (point_export_ && point_export_->preset_row(i)) {
            point_include_->set_enabled(true);
            point_include_->set_checked(point_export_->selected_presets.count(point_export_->preset_names[i - PointExport::Count]), false);
            return;
        }
        bool valid = point_export_ && i >= 0 && i < PointExport::Count && point_export_->available[i];
        point_include_->set_enabled(valid);
        point_include_->set_checked(valid && point_export_->selected[i], false);
    }

    void show_point_parts(int selected) {
        std::vector<ListEntry> rows;
        if (point_export_) {
            const auto &plan = *point_export_;
            for (size_t i = 0; i < PointExport::Count; ++i) {
                auto status = !plan.available[i] ? plan.omission(i) : plan.selected[i] ? "Included" : "Excluded";
                rows.push_back({tr(PointExport::labels[i]), tr(status), {}});
            }
            for (const auto &name : plan.preset_names)
                rows.push_back({tr("Session presets") + " · " + name, tr(plan.selected_presets.count(name) ? "Included" : "Excluded"), {}});
            rows.push_back({tr("Default terminal"), tr("Skipped: local only"), {}});
            for (const auto &type : plan.missing_types) rows.push_back({type, tr("Skipped: not in point"), {}});
            save_point_->set_text(tr("Save backup") + " #" + std::to_string(plan.point.sequence));
        } else {
            rows.push_back({tr("Choose Export point to review available sections."), {}, {}});
            save_point_->set_text(tr("Save backup"));
        }
        point_parts_->set_entries(std::move(rows));
        point_parts_->set_selected(selected, false);
        select_point_part(selected);
        save_point_->set_enabled(point_export_ && export_backup_->is_enabled() && !prepared_ && !backup_log_.filesystem);
    }

    void prepare_point_export() {
        int i = history_list_->selected();
        if (saving_ || i < 0 || size_t(i) >= history_entries_.size()) return;
        PointExport plan;
        plan.point = history_entries_[i];
        if (auto error = plan.read()) return set_status(tr(error), true);
        point_export_ = std::move(plan);
        show_point_parts(0);
        set_status(tr("From restore point") + " " + point_export_->point.label());
    }

    void refresh_history() {
        point_export_.reset();
        show_point_parts(-1);
        SettingsHistory::Store store;
        bool named = named_history_->is_checked();
        bool ok = store.open_history(named);
        FileSnapshot log;
        bool readable = ok && store.read_import(log);
        if (readable && !shortcut_timer_) {
            import_log_ = std::move(log);
            if (recovery_other_ && !session_same_version(&reviewed_import_.base, &import_log_.base)) clear_import_review();
        }
        bool pending = readable && import_log_.base.filesystem && !shortcut_timer_;
        review_before_->set_enabled(pending);
        review_proposed_->set_enabled(pending);
        forget_import_->set_enabled(pending);
        if (!recovery_other_) import_state_->set_text(tr(!readable ? SettingsHistory::unavailable : pending ?
            "Interrupted shortcut import. Review keyboard shortcuts below." : "No interrupted shortcut import."));
        history_entries_.clear();
        if (ok) history_entries_ = std::move(store.entries);
        std::vector<ListEntry> rows;
        for (const auto &entry : history_entries_)
            rows.push_back({entry.sequence ? entry.label() : tr(SettingsHistory::invalid), {}, {}});
        if (rows.empty()) rows.push_back({tr(!ok ? SettingsHistory::unavailable : named ?
            "No named configurations yet." : "No restore points yet."), {}, {}});
        history_list_->set_entries(std::move(rows));
        history_list_->set_selected(history_entries_.empty() ? -1 : 0, false);
        rename_configuration_->set_enabled(named && !history_entries_.empty() && !backup_busy_);
    }

    void history_action(bool remove) {
        int index = history_list_->selected();
        if (index < 0 || size_t(index) >= history_entries_.size() || saving_) return;
        auto entry = history_entries_[index];
        if (remove) {
            mode_dialog_->present(tr("Delete restore point?"), entry.label(), tr("Delete"), [this, entry] {
                bool deleted;
                {
                    SettingsHistory::Store store;
                    deleted = store.open_history(entry.named()) && store.erase(entry);
                }
                if (deleted && history_local_ && session_same_version(&entry.version, &preset_file_.base)) reload_presets({});
                refresh_history();
                set_status(tr(deleted ? "Restore point deleted." : SettingsHistory::unavailable), !deleted);
            });
            return;
        }
        FileSnapshot file;
        SettingsHistory::Local local;
        {
            SettingsHistory::Store store;
            if (!store.open_history(entry.named()) || !store.read_point(entry, file, local))
                return set_status(tr(SettingsHistory::invalid), true);
        }
        preview_backup(std::move(file), std::move(local));
    }

    bool capture_comparison(const FileSnapshot &file, SettingsBackup::Comparison &review,
                            SettingsTransfer::Mime::Preview &mime, const std::optional<SettingsTransfer::Screen::Layout> &display, FileSnapshot &desktop,
                            TerminalChoice &emulator, bool local, const SettingsTransfer::Wallpaper::Snapshot &image) {
        auto &versions = review.revisions;
        auto home = getenv("HOME");
        if (!home || *home != '/' || !file.matches(file.base)) return false;
        for (const auto &profile : backup_profiles_) if (!versions.observe(profile.path)) return false;
        if (!versions.observe(desktop_path_) || !versions.observe("/etc/szpontdesktop.conf") ||
            (!review.associations.empty() && !versions.observe(XdgRegistry::defaults_path()))) return false;
        if (display) {
            SzpontDesktop::DisplayProfile profile;
            auto modes = X11Backend::instance().display_modes();
            if (profile.capture() == DisplayReply::Kept &&
                versions.observe(std::string(home) + "/.szpontos-display") && profile.unchanged()) {
                review.display_readable = true;
                for (auto &m : modes) if (m.current)
                    if (auto preferred = profile.preferred(modes, m)) review.saved_modes.push_back(*preferred);
            }
        }
        ProfileRead status;
        auto &disk = review.account;
        disk.term = TerminalProfiles::instance().read(&status);
        if (status != ProfileRead::Loaded && status != ProfileRead::Missing) return false;
        auto raw = ThemeManager::snapshot_appearance(status);
        if (status != ProfileRead::Loaded && status != ProfileRead::Missing) return false;
        disk.look = raw;
        SzpontDesktop::DesktopConfig config;
        if (!raw.has_pinned_apps && !SzpontDesktop::ConfigSources().read(config)) return false;
        load_desktop_defaults(disk.look, &config);
        normalize_appearance(disk.look);
        review.compare_image(image);
        disk.session = session_settings(1);
        if ((session_read_profile(home, &disk.session) && errno != ENOENT) || !mime.read(review.associations)) return false;
        if (local && (!desktop.capture(desktop_path_, TerminalChoice::limit) || !emulator.parse(desktop.data) ||
            (desktop.base.filesystem && (desktop.original.st_uid != geteuid() || (desktop.original.st_mode & 0022))))) return false;
        desktop.data.clear();
        auto pending = current_preset();
        SettingsPresets::Draft base{saved_region_, displayed_app_, saved_terminal_};
        bool look_changed = !(disk.look == displayed_app_) || !(raw == saved_app_);
        bool changed = session_difference(&saved_region_, &disk.session) || look_changed || !(disk.term == saved_terminal_);
        if (changed && !review.rebase(base, pending)) return false;
        if (!versions.stable() || !file.matches(file.base)) return false;
        for (auto &profile : backup_profiles_) profile.base = versions.versions.at(profile.path);
        if (changed) {
            saved_region_ = disk.session;
            pending_region_ = pending.session;
            saved_app_ = raw;
            displayed_app_ = disk.look;
            pending_app_ = pending.look;
            saved_terminal_ = disk.term;
            terminal_.load(pending.term);
            sync_region();
            region_dirty_ = session_difference(&saved_region_, &pending_region_) & (SESSION_LANG | SESSION_LAYOUT | SESSION_ZONE);
            sync_display_input();
            if (look_changed) {
                bool copy = wall_copy_->is_checked(), edited = wallpaper_edited_;
                sync_appearance();
                if (edited) {
                    wall_copy_->set_checked(copy, false);
                    wallpaper_edited_ = true;
                }
            }
            preview_terminal();
            mark_dirty();
        }
        return true;
    }

    void preview_backup(FileSnapshot file, std::optional<SettingsHistory::Local> local) {
        SettingsPresets::Draft check;
        XdgRegistry::Choices choices;
        SettingsTransfer::Mime::Preview preview;
        std::optional<SettingsTransfer::Screen::Layout> screen;
        std::optional<FoldersTransfer::Locations> dirs;
        WallpaperSource source;
        SettingsTransfer::Startup::Choices startup;
        SettingsPins::Preview pins;
        std::string shell;
        ViewerTransfer::Section viewer;
        EditorTransfer::Section editor;
        Desks::Section workspaces;
        Places::Section bookmarks;
        RuleSection rules;
        Clips::Section snippets;
        Launcher::Section queries;
        Searches::Sections catalogs;
        Bindings::Section keys;
        Sets::Section sets;
        Regions::Section regions;
        Named::Section named;
        DocPins::Section documents;
        Calc::Section calc;
        if (auto error = decode_preset(file.data, check, true, &choices, &screen, &dirs, &source.embedded, &startup, &pins, &shell, &viewer, &workspaces, &editor, &bookmarks, &rules, &snippets, &queries, &catalogs, &keys, &sets, &regions, &named, &documents, &calc))
            return set_status(tr(error), true);
        SettingsBackup::Comparison review;
        review.associations = std::move(choices);
        FileSnapshot desktop;
        TerminalChoice emulator;
        if (!capture_comparison(file, review, preview, screen, desktop, emulator, bool(local), source.embedded))
            return set_status(tr("Resolve pending edits or refresh the account comparison."), true);
        if (source.embedded) {
            source.selected.st_size = source.embedded->bytes.size();
            source.choose_destination(source.embedded->bytes.front());
            check.look.wallpaper = "/-";
        }
        if (local) local->overlay(check);
        review.source = check;
        comparison_ = std::move(review);
        // Optional sections now own their decoded data. Keep the original
        // file version as the source guard through Apply.
        backup_hash_ = settings_hash(file.data.data(), file.data.size());
        std::string{}.swap(file.data);
        history_desktop_ = std::move(desktop);
        history_emulator_ = std::move(emulator);
        history_local_ = std::move(local);
        clear_import_review();
        backup_keys_ = std::move(keys);
        key_apps_.entries.clear();
        if (backup_keys_) for (auto &id : backup_keys_->apps) {
            auto app = pins.available.find(id);
            if (app != pins.available.end()) key_apps_.entries.insert(*app);
        }
        reset_key_preview();
        backup_catalogs_ = std::move(catalogs);
        for (auto app : Searches::apps) read_catalog(app);
        read_queries(std::move(queries));
        read_clips(std::move(snippets));
        backup_rules_ = std::move(rules);
        preview_rules_ = {};
        selected_rules_.clear();
        rule_imports_->set_selected(-1);
        rule_names_.load();
        // Only a complete local restore point can offer undoing a new rule.
        // Absence in a selective portable export never means deletion.
        if (backup_rules_ && PlacementStore::read_rules(preview_rules_) && history_local_) {
            for (const auto &[id, target] : preview_rules_.values) backup_rules_->try_emplace(id, 0);
        }
        backup_bookmarks_ = std::move(bookmarks);
        read_bookmarks();
        preview_preferences(editor, viewer);
        backup_workspaces_ = std::move(workspaces);
        workspace_readable_ = backup_workspaces_ && workspace_base_.capture();
        for (auto &field : workspace_fields_) field->set_checked(false, false);
        include_emulator_->set_checked(false, false);
        reset_shell_preview(history_local_ ? history_local_->shell : std::move(shell));
        include_wallpaper_->set_checked(!source.destination.empty() && !comparison_.identical_image, false);
        backup_preview_->set_embedded(source);
        backup_dirs_ = std::move(dirs);
        folder_rows_ = {};
        folder_profile_ = {};
        folder_selector_ = {};
        folder_comparison_->set_selected(-1, false);
        if (backup_dirs_) {
            folder_profile_.path = dirs_path_;
            if (session_probe_name(dirs_path_.c_str(), &folder_profile_.base) ||
                !folder_selector_.capture(selector_path_, 220)) folder_profile_ = {};
            for (int i = 0; i < DirCount; ++i) {
                auto &target = folder_rows_[i].target;
                target.value = (*backup_dirs_)[i];
                if (!target.probe(target.identity)) target.identity = {};
            }
        }
        set_screen_source(std::move(screen));
        mime_preview_ = std::move(preview);
        reviewed_handlers_.clear();
        preset_mime_ = {};
        show_save_types(0);
        update_types_->set_enabled(false);
        pin_preview_ = std::move(pins);
        local_pins_.reset();
        // Preserve the source's effective order when account defaults differ.
        pin_mode_->set_selected(check.look.has_pinned_apps || (!history_local_ && check.look.pinned_apps != displayed_app_.pinned_apps)
                                ? RestorePins : InheritPins);
        pin_comparison_->set_selected(-1, false);
        backup_startup_ = std::move(startup);
        refresh_startup_preview(file);
        startup_comparison_->set_selected(-1, false);
        mime_comparison_->set_selected(-1, false);
        preset_list_->set_selected(-1, false);
        preset_name_->set_text({});
        rename_preset_->set_enabled(false);
        delete_preset_->set_enabled(false);
        portable_ = true;
        cancel_import_->set_enabled(true);
        preset_file_ = std::move(file);
        conflicts_only_->set_checked(false, false);
        reset_sets(std::move(sets));
        backup_regions_ = std::move(regions);
        backup_named_ = std::move(named);
        backup_documents_ = std::move(documents);
        backup_calc_ = calc;
        refresh_calc_import();
        refresh_document_import();
        show_comparison(true, false);
        refresh_named_import();
        refresh_region_import();
        if (active_tab_ != presets_tab_ || browse_index_ >= 0) select_tab(presets_tab_);
        else preview_preset();
        scroll_->set_scroll_y(comparison_card_->pos().y);
        set_status(tr("Review the backup below. No changes staged."));
    }

private:
    using BackupState = SettingsBackup::State;
    file_version_t backup_log_{};
    std::shared_ptr<Button> export_backup_, finish_backup_, discard_backup_;
    std::shared_ptr<Label> backup_state_, backup_path_;
    const char *backup_message_ = "No pending export.";

    static const char *backup_message(BackupState state) {
        switch (state) {
        case BackupState::Empty: return "No pending export.";
        case BackupState::Pending: return "Backup not published. Finish or discard the export.";
        case BackupState::Unsynced: return "Backup published. Finish to confirm synchronization.";
        case BackupState::Conflict: return "File or folder changed. Export blocked to prevent overwrite.";
        case BackupState::PointChanged: return "Restore point changed or deleted. Export blocked.";
        case BackupState::Unavailable: return "Cannot check export. Refresh to retry.";
        case BackupState::Invalid: return "Invalid export record. Recovery blocked.";
        case BackupState::Complete: return "Backup exported.";
        case BackupState::Discarded: return "Export discarded. Destination left untouched.";
        default: return "Cannot export backup. Check destination and retry.";
        }
    }

    static constexpr auto capture_changed = "Saved settings changed or could not be read. Prepare the backup again.";
    static const char *validate_backup(const std::string &bytes, const std::set<std::string> &themes) {
        SettingsPresets::Draft core;
        if (auto error = SettingsTransfer::decode(bytes, {}, core)) return error;
        auto pins = core.look;
        pins.has_pinned_apps = true;
        SzpontDesktop::DesktopConfig parsed;
        parsed.apply(pins);
        if (pins.pinned_apps.size() > 1024 || join_csv(parsed.pinned_apps) != pins.pinned_apps)
            return SettingsTransfer::invalid;
        return themes.count(core.look.theme) ? nullptr : "This theme could not be loaded.";
    }

    struct Capture {
        std::vector<DisplayMode> modes;
        Clips::Snapshot export_clips_;
        Launcher::Snapshot export_queries_;
        Searches::FileExport file_export_;
        Sets::Snapshot set_export_;
        Regions::Snapshot region_export_;
        Named::Snapshot named_export_;
        DocPins::Snapshot document_export_;
        Calc::Snapshot calc_export_;

        const char *run(SettingsBackup::Snapshot &out, const std::set<std::string> &themes,
                        const std::string &configuration = {}) const {
            const auto &s = out.selected;
            SettingsPresets::Draft core;
            ProfileRead status;
            const auto root = ProfileIO::profile_directory();
            if (root.empty() || !out.observe(root + "/terminal.conf") || !out.observe(root + "/appearance.conf") ||
                !out.observe(root.substr(0, root.rfind('/')) + "/szpontdesktop.conf") ||
                !out.observe("/etc/szpontdesktop.conf")) return capture_changed;
            // Both readers acquire a shared settings lock. Pin their revisions
            // first and recheck under the exclusive coordinator below.
            core.term = TerminalProfiles::instance().read(&status);
            if (status != ProfileRead::Loaded && status != ProfileRead::Missing) return capture_changed;
            core.look = ThemeManager::snapshot_appearance(status);
            if (status != ProfileRead::Loaded && status != ProfileRead::Missing) return capture_changed;
            SzpontDesktop::DesktopConfig desktop;
            if (!core.look.has_pinned_apps && !SzpontDesktop::ConfigSources().read(desktop)) return capture_changed;
            load_desktop_defaults(core.look, &desktop);
            normalize_appearance(core.look);
            SettingsJournal lock;
            if (!lock.begin(false, root, XdgRegistry::defaults_path()) ||
                !out.observe_profiles(lock)) return capture_changed;
            const auto &dirs_path_ = lock.path(SETTINGS_DIRS);
            const auto &selector_path_ = lock.path(SETTINGS_XDG);
            core.session = session_settings(1);
            if (session_read_profile(getenv("HOME"), &core.session) && errno != ENOENT) return capture_changed;
            SettingsHistory::Local local;
            if (!configuration.empty()) {
                local.shell = core.term.shell;
                FileSnapshot file;
                TerminalChoice emulator;
                if (!file.capture(lock.path(SETTINGS_DESKTOP), TerminalChoice::limit) ||
                    (file.base.filesystem && (file.original.st_uid != geteuid() || (file.original.st_mode & 0022))) ||
                    !emulator.parse(file.data)) return capture_changed;
                if (!emulator.records.empty()) local.emulator = emulator.records.back();
                if (!local.valid()) return capture_changed;
            }
            if (!s.wallpaper) core.look.wallpaper = "/-";
            SzpontDesktop::DisplayProfile profile;
            WallpaperSource source;
            if (s.wallpaper && !SettingsTransfer::artwork(core.look.wallpaper)) {
                source.path = core.look.wallpaper;
                if (!source.inspect()) return "Wallpaper invalid or changed. Select a readable PNG or JPEG.";
                out.wallpaper_version = source.version;
            }
            XdgRegistry::Choices choices;
            if (s.mime && !SettingsTransfer::Mime::capture(choices)) {
                return "Cannot read saved associations. Check Default apps or exclude them from export.";
            }
            std::optional<SettingsTransfer::Screen::Layout> screen;
            if (s.screen) {
                if (profile.capture() == DisplayReply::Kept) screen = SettingsTransfer::Screen::capture(modes);
                if (configuration.empty() && (!screen || !profile.unchanged()))
                    return "Cannot capture active displays. Check displays or exclude them from export.";
            }
            std::optional<FoldersTransfer::Locations> dirs;
            if (s.dirs) {
                auto saved = DirectoryRequest{0, dirs_path_, selector_path_}.run();
                if (!saved.ok) return "Cannot read folder settings";
                const auto &base = saved.profile;
                dirs.emplace();
                for (int i = 0; i < DirCount; ++i) {
                    auto path = home_location(expand_dir(base.displayed(DocumentsDir + i)));
                    (*dirs)[i] = FoldersTransfer::portable(path) ? path : "?";
                }
            }
            std::string image;
            if (!source.path.empty() && !source.matches(&image))
                return "Wallpaper invalid or changed. Select a readable PNG or JPEG.";
            SettingsTransfer::Startup::Choices startup;
            if (s.startup) {
                if (!SettingsTransfer::Startup::capture(startup)) {
                    return "Cannot read saved startup apps. Retry or exclude them from export.";
                }
            }
            ViewerTransfer::Section viewer;
            EditorTransfer::Section editor;
            EditorTransfer::Snapshot saved_editor;
            ViewerTransfer::Profile saved_viewer;
            if (s.editor && !EditorTransfer::capture(saved_editor)) return editor_error;
            if (s.viewer && !ViewerTransfer::capture(saved_viewer)) return viewer_error;
            if (s.editor && saved_editor.file.base.filesystem) editor = saved_editor.values;
            if (s.viewer && saved_viewer.version.filesystem) viewer = saved_viewer.values;
            Desks::Section workspaces;
            if (s.workspaces && !SettingsBackup::Snapshot::capture_workspaces(workspaces)) {
                return workspace_error;
            }
            Places::Section bookmarks;
            if (s.bookmarks && !SettingsBackup::Snapshot::capture_bookmarks(
                    bookmark_mapping(dirs_path_, selector_path_), bookmarks)) {
                return "Cannot read bookmarks. Retry or exclude them from export.";
            }
            RuleSection rules;
            if (s.rules) {
                PlacementStore::RuleSnapshot saved;
                if (!PlacementStore::read_rules(saved)) {
                    return rule_error;
                }
                for (const auto &[id, skip] : s.skipped_rules) saved.values.erase(id);
                rules = std::move(saved.values);
            }
            Clips::Section snippets;
            if (s.snippets && !SettingsBackup::Snapshot::capture_snippets(export_clips_, s.snippet_marks, snippets)) {
                return "Select snippets for export. If pins changed, toggle export off and on.";
            }
            Launcher::Section queries;
            if (!SettingsBackup::Snapshot::capture_searches(s.queries ? &export_queries_ : nullptr,
                                                         s.query_marks, s.scope, queries)) {
                return "Select searches for export. If changed, toggle export off and on.";
            }
            Searches::Sections catalogs;
            auto files = s.files ? &file_export_ : nullptr;
            if (!SettingsBackup::Snapshot::capture_catalogs(files, s.terminal, catalogs)) {
                return files && files->selected.empty() ? "Select searches for export. If changed, toggle export off and on." :
                                   "Searches changed or unreadable. Toggle export off and on.";
            }
            Bindings::Section keys;
            if (s.keys && !SettingsBackup::Snapshot::capture_shortcuts(keys)) {
                return "Cannot read shortcuts. Retry or exclude them from export.";
            }
            Sets::Section sets;
            if (s.sets && !SettingsBackup::Snapshot::capture_sets(set_export_, s.set_marks, sets)) {
                return s.set_marks.empty() ? "Select document sets first." : Sets::changed;
            }
            Regions::Section regions;
            if (s.regions && !SettingsBackup::Snapshot::capture_regions(region_export_, s.region_marks, regions)) {
                return s.region_marks.empty() ? "Select regional profiles first." : Regions::changed;
            }
            Named::Section named;
            if (s.named && !SettingsBackup::Snapshot::capture_presets(named_export_, s.named_marks, named)) {
                return s.named_marks.empty() ? "Select session presets first." : Named::changed;
            }
            DocPins::Section documents;
            if (s.documents && !out.capture_documents(document_export_, documents)) {
                return document_export_.matches() ? "Select launcher pins first." : DocPins::changed;
            }
            Calc::Section formats;
            if (s.calc_mask) {
                if (!calc_export_.matches()) return Calc::changed;
                formats = {calc_export_.values, s.calc_mask};
                out.versions[calc_export_.path] = calc_export_.version;
            }
            out.bytes = SettingsTransfer::encode(core, choices, screen, dirs, image, startup, s.shell, viewer,
                workspaces, editor, bookmarks, rules, snippets, queries, catalogs, keys, sets, regions, named, documents, formats);
            std::string().swap(image);
            if (auto error = validate_backup(out.bytes, themes)) return error;

            // Fence after the expensive decode too. Reviewed subsets also depend
            // on their store identity and any outstanding recovery intent.
            if (!source.path.empty() && !source.matches()) return capture_changed;
            auto library = [&](const auto &reviewed, const auto &marks) {
                if (!reviewed.matches()) return false;
                out.versions[reviewed.root] = reviewed.directory;
                for (const auto &name : marks) {
                    const auto &file = reviewed.files.at(name);
                    out.versions[file.path] = file.base;
                }
                return true;
            };
            if ((screen && !profile.unchanged()) || (s.editor && !saved_editor.matches()) ||
                (s.viewer && !ViewerTransfer::matches(saved_viewer)) || (s.snippets && !export_clips_.matches()) ||
                (s.queries && !export_queries_.matches()) || (s.files && !file_export_.reviewed.matches()) ||
                (s.sets && !set_export_.matches()) || (s.documents && !document_export_.matches()) ||
                (s.regions && !library(region_export_, s.region_marks)) ||
                (s.named && !library(named_export_, s.named_marks))) return capture_changed;
            if (s.sets) out.versions[set_export_.owner.path()] = set_export_.profile.version;
            if (s.documents) out.versions[document_export_.path] = document_export_.version;
            if (!out.stable()) return capture_changed;
            if (!configuration.empty()) {
                SettingsHistory::Store store;
                return store.save_named(configuration, local, out.bytes);
            }
            // The staged sibling becomes the destination by rename. The
            // account journal is on a potentially different filesystem.
            out.requirements = {out.bytes.size(), 0};
            return nullptr;
        }
    };

    using Prepared = std::shared_ptr<const SettingsBackup::Snapshot>;
    struct BackupJob {
        uint64_t id{};
        std::set<std::string> themes;
        std::shared_ptr<Capture> capture;
        SettingsBackup::Selection selection;
        Prepared image;
        std::optional<PointExport> point;
        std::string configuration;
        std::optional<SettingsHistory::Entry> rename;
        std::optional<FilePicker::SaveTarget> target;
        file_version_t expected{};
        bool resolve{}, discard{};

        struct Result {
            Prepared image;
            const char *error{};
            BackupState state{}, outcome{};
            file_version_t version{};
            std::string path;
            size_t relocatable_bytes{};
            bool resolved{}, handed_off{};
            std::string configuration;
            std::optional<SettingsHistory::Entry> renamed;
        };

        BackupState publish(Result &r) {
            SettingsBackup::Journal journal;
            auto state = journal.load(target.has_value());
            if (expected.filesystem) {
                if (!session_same_version(&expected, &journal.version)) return BackupState::Unavailable;
                if (discard) return journal.discard();
                if (state != BackupState::Pending && state != BackupState::Unsynced) return state;
                if ((r.error = validate_backup(journal.bytes, themes))) return BackupState::Invalid;
                if (!target) return journal.finish();
                return state == BackupState::Pending ? journal.relocate(*target) : state;
            }
            if (!target || state != BackupState::Empty) return state;
            if (point) {
                std::string bytes;
                if ((r.error = point->read(&bytes)) || (r.error = validate_backup(bytes, themes))) return BackupState::Invalid;
                return journal.begin(target->path, bytes, target->version.value_or(file_version_t{}), target->parent, &point->point);
            }
            if (!image) return BackupState::Failed;
            state = journal.begin(*target, *image);
            r.handed_off = journal.version.filesystem != 0;
            return state;
        }

        Result run() {
            Result r;
            r.configuration = configuration;
            if (rename) {
                SettingsHistory::Store store;
                r.error = store.save_named(configuration, {}, {}, &*rename);
                if (!r.error) r.renamed = *rename;
            } else if (capture) {
                auto prepared = std::make_shared<SettingsBackup::Snapshot>();
                prepared->selected = std::move(selection);
                r.error = capture->run(*prepared, themes, configuration);
                if (!r.error && configuration.empty()) r.image = std::move(prepared);
            } else if (resolve) {
                r.resolved = true;
                r.outcome = publish(r);
            }
            SettingsBackup::Journal journal;
            r.state = journal.load();
            r.version = journal.version;
            r.path = journal.path;
            if (r.state == BackupState::Pending && journal.relocatable()) r.relocatable_bytes = journal.bytes.size();
            return r;
        }
    };
    LatestWorker<BackupJob> backup_worker_;
    bool backup_busy_{};
    Prepared prepared_;
    size_t relocatable_bytes_{};
    static constexpr auto preparing = "Preparing saved settings backup…";
    static constexpr auto retry_backup = "Backup ready. Choose a destination or discard the prepared copy.";
    static constexpr auto relocate_backup = "Backup not published. Finish, choose another destination or discard.";

    void save_configuration(bool rename) {
        if (backup_busy_ || saving_) return;
        BackupJob job;
        job.configuration = configuration_name_->text();
        if (!SettingsPresets::valid_name(job.configuration)) return set_status(tr(SettingsHistory::bad_name), true);
        if (rename) {
            int i = history_list_->selected();
            if (i < 0 || size_t(i) >= history_entries_.size() || !history_entries_[i].named()) return;
            job.rename = history_entries_[i];
        } else {
            job.capture = std::make_shared<Capture>();
            job.capture->modes = X11Backend::instance().display_modes();
            auto &s = job.selection;
            s.mime = s.screen = s.dirs = s.wallpaper = s.startup = true;
            s.editor = s.viewer = s.workspaces = s.bookmarks = s.rules = s.keys = s.scope = true;
            s.calc_mask = calc_marks_;
            if (s.calc_mask) job.capture->calc_export_ = calc_export_;
            if (export_documents_->is_checked()) {
                s.documents = true;
                s.positions = export_positions_->is_checked();
                s.document_marks = document_marks_;
                job.capture->document_export_ = document_export_;
            }
        }
        submit_backup(std::move(job));
    }

    void submit_backup(BackupJob job) {
        if (backup_busy_ || saving_) return;
        if (backup_worker_.fd() < 0) return set_status(tr("Cannot start settings worker. Retry Apply."), true);
        backup_busy_ = true;
        for (auto &button : {export_backup_, save_point_, finish_backup_, discard_backup_, save_configuration_, rename_configuration_})
            button->set_enabled(false);
        job.id = 1;
        for (const auto &theme : themes_list_) job.themes.insert(theme.id);
        if (!job.configuration.empty()) set_status(tr("Saving account configuration…"));
        else if (job.capture) set_status(tr(preparing));
        backup_worker_.submit(std::move(job));
    }

    void refresh_backup() {
        if (!picker_ || !picker_->is_visible()) submit_backup({});
    }

    void backup_ready() {
        auto result = backup_worker_.take();
        backup_busy_ = false;
        backup_log_ = result.version;
        relocatable_bytes_ = result.relocatable_bytes;
        if (result.handed_off) {
            prepared_.reset();
            reset_file_export(false);
            reset_set_export(false);
            reset_region_export(false);
            reset_named_export(false);
            reset_document_export(false);
            catalogs_[Searches::Terminal].include->set_checked(false, false);
            reset_query_export(false);
            reset_export_text(false);
        }
        bool empty = result.state == BackupState::Empty;
        if (result.image) prepared_ = result.image;
        backup_message_ = relocatable_bytes_ ? relocate_backup : empty && prepared_ ? retry_backup : backup_message(result.state);
        backup_state_->set_text(tr(backup_message_));
        backup_path_->set_text(result.path);
        export_backup_->set_enabled(empty || relocatable_bytes_);
        export_backup_->set_text(tr(relocatable_bytes_ || prepared_ ? "Choose destination" : "Export backup"));
        save_point_->set_enabled(point_export_ && empty && !prepared_);
        finish_backup_->set_enabled(result.state == BackupState::Pending || result.state == BackupState::Unsynced);
        discard_backup_->set_enabled(backup_log_.filesystem || prepared_);
        save_configuration_->set_enabled(true);
        rename_configuration_->set_enabled(named_history_->is_checked() && !history_entries_.empty());
        if (!result.configuration.empty()) {
            if (!result.error) {
                if (result.renamed && history_local_ && session_same_version(&result.renamed->version, &preset_file_.base))
                    reload_presets({});
                named_history_->set_checked(true, false);
                if (configuration_name_->text() == result.configuration) configuration_name_->set_text({});
            }
            refresh_history();
            return set_status(tr(result.error ? result.error : result.renamed ? "Configuration renamed." :
                                 "Saved account configuration.") + " " + result.configuration, result.error != nullptr);
        }
        if (result.error) return set_status(tr(result.error), true);
        if (result.resolved) {
            set_status(tr(backup_message(result.outcome)), result.outcome != BackupState::Complete && result.outcome != BackupState::Discarded);
        } else if (result.image) {
            set_status(tr(backup_message_), !empty);
            if (empty && prepared_) show_backup_picker(true);
        }
    }

    void resolve_backup(bool discard, const FilePicker::SaveTarget *target = nullptr, PointExport *point = nullptr,
                        file_version_t relocation = {}) {
        if (backup_busy_ || saving_ || (!target && picker_ && picker_->is_visible())) return;
        if (discard && !backup_log_.filesystem && prepared_) {
            prepared_.reset();
            refresh_backup();
            return set_status(tr(backup_message(BackupState::Discarded)));
        }
        BackupJob job;
        job.resolve = true;
        job.discard = discard;
        job.expected = target ? relocation : backup_log_;
        if (target) job.target = *target;
        if (point) job.point = *point;
        else if (target && !relocation.filesystem) job.image = prepared_;
        submit_backup(std::move(job));
    }

    void pick_backup(bool save, std::optional<PointExport> point = {}) {
        if (backup_busy_ || saving_ || (picker_ && picker_->is_visible())) return;
        if (!save || point || prepared_ || relocatable_bytes_) return show_backup_picker(save, std::move(point));
        BackupJob job;
        auto &s = job.selection;
        s.mime = export_mime_->is_checked();
        s.screen = export_screen_->is_checked();
        s.dirs = export_dirs_->is_checked();
        s.wallpaper = export_wallpaper_->is_checked();
        s.startup = export_startup_->is_checked();
        s.shell = export_shell_->is_checked();
        s.viewer = export_viewer_->is_checked();
        s.editor = export_editor_->is_checked();
        s.workspaces = export_workspaces_->is_checked();
        s.bookmarks = export_bookmarks_->is_checked();
        s.rules = export_rules_->is_checked();
        s.snippets = export_text_->is_checked();
        s.queries = export_queries_toggle_->is_checked();
        s.scope = export_scope_->is_checked();
        s.files = catalogs_[Searches::Files].include->is_checked();
        s.terminal = catalogs_[Searches::Terminal].include->is_checked();
        s.keys = export_keys_->is_checked();
        s.sets = export_sets_->is_checked();
        s.regions = export_regions_->is_checked();
        s.named = export_named_->is_checked();
        s.documents = export_documents_->is_checked();
        s.positions = export_positions_->is_checked();
        s.calc_mask = calc_marks_;
        job.capture = std::make_shared<Capture>();
        auto &c = *job.capture;
        if (s.screen) c.modes = X11Backend::instance().display_modes();
        if (s.rules) s.skipped_rules = skipped_rules_;
        if (s.snippets) { c.export_clips_ = export_clips_; s.snippet_marks = export_marks_; }
        if (s.queries) { c.export_queries_ = export_queries_; s.query_marks = query_marks_; }
        if (s.files) { c.file_export_ = file_export_; s.file_marks = file_export_.selected; }
        if (s.sets) { c.set_export_ = set_export_; s.set_marks = set_marks_; }
        if (s.regions) { c.region_export_ = region_export_; s.region_marks = region_marks_; }
        if (s.named) { c.named_export_ = named_export_; s.named_marks = named_marks_; }
        if (s.documents) { c.document_export_ = document_export_; s.document_marks = document_marks_; }
        if (s.calc_mask) c.calc_export_ = calc_export_;
        submit_backup(std::move(job));
    }

    void show_backup_picker(bool save, std::optional<PointExport> point = {}) {
        const char *home = getenv("HOME");
        std::string initial = home && *home == '/' ? home : "/";
        if (save) {
            if (initial != "/") initial += '/';
            initial += point ? "settings-" + std::to_string(point->point.sequence) + ".szsettings" : "settings.szsettings";
        }
        picker_ = std::make_shared<FilePicker>(tr(save ? "Export backup" : "Import backup"), save, initial, &window_,
            std::vector<FilePicker::Filter>{{tr("Settings backup"), {"szsettings"}}});
        if (save) {
            picker_->set_save_extension(".szsettings");
            file_version_t relocation{};
            if (!point && relocatable_bytes_) {
                relocation = backup_log_;
                picker_->set_save_requirements({relocatable_bytes_, 0});
            } else if (!point && prepared_) picker_->set_save_requirements(prepared_->requirements);
            picker_->on_save().connect([this, relocation, point = std::move(point)](const FilePicker::SaveTarget &target) mutable {
                resolve_backup(false, &target, point ? &*point : nullptr, relocation);
            });
        } else {
            picker_->on_path.connect([this](const std::string &path) { open_backup(path); });
        }
        picker_->show();
    }

    void reset_shell_preview(std::string name) {
        backup_shell_ = std::move(name);
        include_shell_->set_checked(false, false);
        local_shells_.clear();
        if (history_local_) {
            ShellTransfer::Program exact{backup_shell_};
            if (exact.probe(exact.version)) local_shells_.push_back(exact);
        } else if (!backup_shell_.empty()) local_shells_ = ShellTransfer::available();
        int selected = 0;
        for (size_t i = 0; i < local_shells_.size(); ++i)
            if (history_local_ || ShellTransfer::id(local_shells_[i].path) == backup_shell_) selected = int(i + 1);
        update_shell_preview(selected);
    }

    void update_shell_preview(int selected) {
        std::vector<std::string> options{tr("Keep current shell")};
        bool found = false;
        for (const auto &program : local_shells_) {
            options.push_back(program.path);
            if (history_local_ || ShellTransfer::id(program.path) == backup_shell_) found = true;
        }
        shell_target_->set_options(std::move(options));
        shell_target_->set_selected(selected, false);
        include_shell_->set_enabled(!local_shells_.empty());
        shell_target_->set_enabled(!local_shells_.empty() && include_shell_->is_checked());
        shell_summary_->set_text(backup_shell_.empty() ? tr("No shell preference in backup.") :
            tr("Shell in backup") + ": " + backup_shell_ + (found ? "" : " — " + tr("Unavailable")) +
            "   ·   " + tr("Current shell") + ": " + terminal_.draft().shell);
    }

    const ShellTransfer::Program *selected_shell() const {
        int index = shell_target_->selected();
        if (!portable_ || !include_shell_->is_checked() || index <= 0 || size_t(index) > local_shells_.size())
            return nullptr;
        return &local_shells_[index - 1];
    }

    const char *selected_draft(SettingsPresets::Draft &next) const {
        if (!portable_ && (backup_editor_ || backup_viewer_ || !mime_preview_.rows.empty()) && !desktop_section_->is_checked() &&
            !include_screen_->is_checked() && std::none_of(sections_.begin(), sections_.end(),
                [](const auto &section) { return section->is_checked(); })) {
            next = current_preset();
            if (backup_editor_ || backup_viewer_) {
                SettingsPresets::Draft source;
                if (auto error = source.decode_record(preset_file_.data)) return error;
                next.mime = std::move(source.mime);
                next.editor = std::move(source.editor);
                next.viewer = std::move(source.viewer);
                return nullptr;
            }
            return next.decode_associations(preset_file_.data);
        }
        if (portable_) {
            next = comparison_.source;
            next.term.shell = terminal_.draft().shell;
            if (next.look.wallpaper == "/-") next.look.wallpaper = pending_app_.wallpaper;
            if (sections_[SettingsPresets::Zone]->is_checked() && !zone_available()) return "Time zone unavailable";
            if (sections_[SettingsPresets::Look]->is_checked() && !look_available()) return "This theme could not be loaded.";
        } else if (auto error = decode_preset(preset_file_.data, next)) return error;
        if (portable_ && !sections_[SettingsPresets::Terminal]->is_checked()) next.term = terminal_.draft();
        if (auto program = selected_shell()) {
            ImportField guard{{}, {}, {}, {}, *program, bool(history_local_)};
            if (!guard.shell_matches()) return shell_changed;
            next.term.shell = program->path;
        }
        auto look = sections_[SettingsPresets::Look]->is_checked() ? next.look : pending_app_;
        const auto &source = backup_preview_->source();
        if (source.embedded && !comparison_.identical_image && include_wallpaper_->is_checked() && sections_[SettingsPresets::Look]->is_checked())
            look.wallpaper = source.destination;
        SettingsTransfer::copy_desktop(look, desktop_section_->is_checked() ? next.look : pending_app_);
        // Show an explicit override when the target inherits different pins.
        if (portable_ && desktop_section_->is_checked()) {
            if (pin_mode_->selected() == LocalPins) {
                const auto &local = local_pins_ ? *local_pins_ : pending_app_;
                look.has_pinned_apps = local.has_pinned_apps;
                look.pinned_apps = local.pinned_apps;
            } else if (pin_mode_->selected() == InheritPins) {
                look.has_pinned_apps = false;
                look.pinned_apps = displayed_app_.has_pinned_apps ? "" : displayed_app_.pinned_apps;
            } else {
                std::vector<std::string> ids;
                for (const auto &row : pin_preview_.rows) {
                    if (row.target.empty()) continue;
                    if (!pin_preview_.available.count(row.target)) return "Unavailable or incompatible application";
                    ids.push_back(row.target);
                }
                look.has_pinned_apps = true;
                look.pinned_apps = join_csv(ids);
                SzpontDesktop::DesktopConfig parsed;
                parsed.apply(look);
                if (look.pinned_apps.size() > 1024 || parsed.pinned_apps != ids) return SettingsTransfer::invalid;
            }
        } else if (desktop_section_->is_checked() && !look.has_pinned_apps &&
            look.pinned_apps != join_csv(SzpontDesktop::DesktopConfig::load().pinned_apps)) look.has_pinned_apps = true;
        next.look = std::move(look);
        if (portable_ && !comparison_.preserve(current_preset(), next)) return SettingsTransfer::invalid;
        return nullptr;
    }

    void refresh_startup_preview(const FileSnapshot &file) {
        SettingsCatalog::Startup entries;
        if (!backup_startup_.empty() && SettingsCatalog::read_startup(entries)) entries.clear();
        startup_rows_ = SettingsTransfer::Startup::compare(backup_startup_, entries, file);
    }

    SettingsTransfer::Startup::Row *selected_startup_row() {
        int i = startup_comparison_->selected();
        return i >= 0 && size_t(i) < startup_rows_.size() ? &startup_rows_[i] : nullptr;
    }

    void sync_startup_switch() {
        auto row = selected_startup_row();
        include_startup_->set_enabled(row && row->selectable() && !startup_drafts_.count(row->id));
        include_startup_->set_checked(row && row->selected, false);
    }

    void preview_startup(std::vector<ListEntry> &changes) {
        using SettingsTransfer::Startup::Intent;
        auto state = [](bool on) { return tr(on ? "On" : "Off"); };
        std::vector<ListEntry> rows;
        int index = startup_comparison_->selected();
        for (auto &row : startup_rows_) {
            auto pending = startup_drafts_.find(row.id);
            auto title = row.id;
            auto from = row.base ? startup_label(row.base->preference()) : tr("(missing)");
            auto to = row.intent == Intent::Default ? tr("Default") : state(row.intent == Intent::Enable);
            if (row.base) to = (row.intent == Intent::Default ? tr("Default") + " · " : "") + startup_label(row.preference());
            if (pending != startup_drafts_.end()) {
                bool agrees = !row.conflict && row.base && pending->second == row.preference();
                title = tr(agrees ? "Pending: " : "Conflict: ") + title;
                if (!agrees) from = tr("Pending: ") + startup_label(pending->second);
                row.selected = false;
            } else if (row.conflict) title = tr("Conflict: ") + title;
            else if (!row.base || !row.base->editable) title = tr("Unavailable") + " • " + title;
            if (!row.selectable()) row.selected = false;
            auto detail = from + " → " + to;
            if (row.selected) {
                changes.push_back({tr("Startup ") + row.id, detail, {}});
                title = "✓ " + title;
            }
            rows.push_back({title, detail, {}});
        }
        if (rows.empty()) rows.push_back({tr("No startup apps to import."), {}, {}});
        startup_comparison_->set_entries(std::move(rows));
        startup_comparison_->set_selected(index < 0 ? 0 : index, false);
        sync_startup_switch();
    }

    bool validate_startup_preview() {
        SettingsCatalog::Startup entries;
        size_t switches = 0;
        bool schedule = false;
        auto count = [&](const auto &base, StartupPreference value) {
            switches += startup_saved(base).enabled != value.enabled;
            schedule |= !(base.schedule == value.schedule);
        };
        for (const auto &[id, value] : startup_drafts_)
            if (auto base = find_startup(startup_entries_, id)) count(*base, value);
        bool loaded = false;
        for (auto &row : startup_rows_) {
            if (!row.selected) continue;
            if (row.base) count(*row.base, row.preference());
            if (switches + schedule > SETTINGS_STARTUP_MAX) {
                set_status(tr("Select at most 64 startup changes per Apply."), true);
                return false;
            }
            if (!loaded && SettingsCatalog::read_startup(entries)) {
                set_status(tr(profile_changed), true);
                return false;
            }
            loaded = true;
            auto current = find_startup(entries, row.id);
            if (!row.selectable() || startup_drafts_.count(row.id) || !current ||
                !row.base->same_profile(*current) || !same_startup(*row.base, *current) || !row.guard.entries_match(false)) {
                row.conflict = true;
                preview_preset();
                set_status(tr("Startup ") + row.id + tr(" changed elsewhere."), true);
                return false;
            }
        }
        return true;
    }

    SettingsTransfer::Mime::Comparison *selected_comparison() {
        int i = mime_comparison_->selected();
        return i >= 0 && size_t(i) < mime_preview_.rows.size() ? &mime_preview_.rows[i] : nullptr;
    }

    void sync_mime_switch() {
        auto row = selected_comparison();
        include_mime_->set_enabled(row && row->available && row->changed && !app_drafts_.count(row->mime));
        include_mime_->set_checked(row && row->selected, false);
    }

    void preview_associations(std::vector<ListEntry> &changes) {
        preview_types_->set_enabled(!portable_ && !mime_preview_.rows.empty());
        auto display = [](const std::string &id) { return id.empty() ? tr("Inherited") : id + ".desktop"; };
        std::vector<ListEntry> rows;
        int index = mime_comparison_->selected();
        for (auto &row : mime_preview_.rows) {
            auto old = row.valid ? display(row.current) : tr("Multiple or invalid defaults");
            if (row.valid && row.current.empty() && !row.effective.empty()) old += " (" + row.effective + ")";
            auto pending = app_drafts_.find(row.mime);
            if (pending != app_drafts_.end()) {
                row.selected = false;
                old = tr("Pending: ") + display(pending->second);
            }
            std::string title = row.mime;
            if (!row.available) title += " • " + tr("Unavailable or incompatible application");
            else if (!row.valid) title += " • " + tr("Repair in Default apps first.");
            auto detail = old + " → " + display(row.target);
            if (row.selected) {
                changes.push_back({title, detail, {}});
                title = "✓ " + title;
            }
            rows.push_back({title, detail, {}});
        }
        if (rows.empty()) rows.push_back({tr("No document associations to import."), {}, {}});
        mime_comparison_->set_entries(std::move(rows));
        mime_comparison_->set_selected(index < 0 ? 0 : index, false);
        sync_mime_switch();
    }

    void set_screen_source(std::optional<SettingsTransfer::Screen::Layout> screen,
                           std::optional<SettingsPresets::PresetDisplay> named = {}) {
        named_screen_ = std::move(named);
        backup_screen_ = std::move(screen);
        if (named_screen_) backup_screen_ = SettingsTransfer::Screen::Layout{{named_screen_->mode}};
        assignments_.clear();
        include_screen_->set_checked(false, false);
        reviewed_screen_.reset();
        screen_profile_ = {};
        if (!backup_screen_) return;
        refresh_modes();
        assignments_ = backup_screen_->suggest(modes_);
        if (auto home = getenv("HOME"); home && *home == '/') {
            screen_profile_.path = std::string(home) + "/.szpontos-display";
            if (session_probe_name(screen_profile_.path.c_str(), &screen_profile_.base)) screen_profile_ = {};
        }
    }

    const DisplayMode *screen_target(size_t i) const {
        if (named_screen_) return named_screen_->match(modes_);
        if (i >= assignments_.size() || assignments_[i].empty()) return nullptr;
        return backup_screen_->outputs[i].match(modes_, assignments_[i]);
    }

    void show_screen_targets(int index) {
        local_outputs_.clear();
        std::vector<ListEntry> rows;
        int selected = -1;
        if (backup_screen_ && !named_screen_ && index >= 0 && size_t(index) < assignments_.size()) {
            const auto &src = backup_screen_->outputs[index];
            rows.push_back({tr("Skip this monitor"), src.connector, {}});
            local_outputs_.push_back({});
            selected = 0;
            for (auto &m : modes_) if (m.current && src.match(modes_, m.name)) {
                if (assignments_[index] == m.name) selected = int(rows.size());
                auto used = std::find(assignments_.begin(), assignments_.end(), m.name);
                auto label = used == assignments_.end() ? std::string{} : backup_screen_->outputs[used - assignments_.begin()].connector;
                rows.push_back({mode_label(m), label.empty() ? tr("Available display mode") : tr("Mode in backup") + " · " + label, {}});
                local_outputs_.push_back(m.name);
            }
        }
        screen_targets_->set_entries(std::move(rows));
        screen_targets_->set_selected(selected, false);
    }

    void preview_screen(std::vector<ListEntry> &changes) {
        std::vector<ListEntry> rows;
        reviewed_screen_.reset();
        int selected = screen_comparison_->selected();
        bool ready = mode_key_.empty() && !screen_profile_.path.empty() && (!portable_ || comparison_.display_readable);
        std::set<unsigned long> routes;
        if (backup_screen_) for (size_t i = 0; i < assignments_.size(); ++i) {
            auto &src = backup_screen_->outputs[i];
            DisplayMode saved{};
            saved.name = src.connector; saved.width = src.width; saved.height = src.height; saved.millihertz = src.millihertz;
            auto target = screen_target(i);
            auto current = std::find_if(modes_.begin(), modes_.end(), [&](auto &m) {
                return target && m.current && m.output == target->output;
            });
            // A clone group is one hardware change. Never include a skipped peer.
            if (target && !named_screen_) for (auto peer : target->outputs) {
                bool included = false;
                for (size_t j = 0; j < assignments_.size(); ++j) {
                    auto other = screen_target(j);
                    if (other && other->output == peer && other->mode == target->mode) included = true;
                }
                if (!included) { target = nullptr; break; }
            }
            std::string status = tr("Monitor or mode unavailable. Display skipped.");
            if (target && current != modes_.end()) {
                status = mode_label(*current) + " → " + mode_label(*target);
                if (!mode_key_.empty()) status = tr("Display draft already pending");
                else if (!ready) status = tr("Cannot save display profile.");
                if (ready && routes.insert(target->crtc).second && include_screen_->is_checked()) {
                    if (!reviewed_screen_) {
                        reviewed_screen_ = ScreenImport{{target->key, preset_file_.path, preset_file_.base, screen_profile_},
                                                        *current, *target, bool(named_screen_)};
                        reviewed_screen_->portable = !named_screen_;
                    } else reviewed_screen_->others.push_back({*current, *target});
                    changes.push_back({tr("Resolution"), status, {}});
                }
            }
            rows.push_back({mode_label(saved), status, {}});
        }
        ready = ready && !routes.empty();
        include_screen_->set_enabled(ready);
        if (!ready) include_screen_->set_checked(false, false);
        if (rows.empty()) rows.push_back({tr("No display mode to import."), {}, {}});
        if (selected < 0 || size_t(selected) >= rows.size()) selected = 0;
        screen_comparison_->set_entries(std::move(rows));
        screen_comparison_->set_selected(selected, false);
        show_screen_targets(selected);
    }

    bool folder_editable(int i) const {
        return backup_dirs_ && i >= 0 && i < DirCount && !dirs_loading_ && !migration_.pending() && config_base_[DirsFile].readable &&
               !folder_profile_.path.empty() && session_same_version(&folder_profile_.base, &config_base_[DirsFile].version) &&
               folder_selector_.data == selector_base_ && dir_boxes_[i]->text() == config_base_[DirsFile].displayed(DocumentsDir + i);
    }

    void sync_folder_switch() {
        int i = folder_comparison_->selected();
        bool ready = folder_editable(i);
        map_folder_->set_enabled(ready && dir_worker_.fd() >= 0);
        include_dir_->set_enabled(ready && folder_rows_[i].target.value != dir_boxes_[i]->text() &&
                                  (folder_rows_[i].target.identity.filesystem || folder_rows_[i].target.value == "$HOME/"));
        include_dir_->set_checked(ready && folder_rows_[i].selected, false);
    }

    void preview_folders(std::vector<ListEntry> &changes) {
        std::vector<ListEntry> rows;
        int index = folder_comparison_->selected();
        if (backup_dirs_) for (int i = 0; i < DirCount; ++i) {
            auto &row = folder_rows_[i];
            auto title = tr(field_names[DocumentsDir + i]);
            auto old = dir_boxes_[i]->text();
            auto &value = row.target.value;
            auto proposed = value == "?" ? tr("Choose folder") : value;
            if (!folder_editable(i)) {
                row.selected = false;
                if (dirs_loading_) title += " • " + tr("Loading folders…");
                else if (old != config_base_[DirsFile].displayed(DocumentsDir + i)) old = tr("Pending: ") + old;
                else title += " • " + tr("Unavailable");
            } else if (!row.target.identity.filesystem && value != "$HOME/") {
                title += " • " + tr("Choose folder");
            }
            auto detail = old + " → " + proposed;
            if (row.selected) {
                if (detail.size() > 52) {
                    changes.push_back({title + " (1)", old, {}});
                    changes.push_back({title + " (2)", "→ " + proposed, {}});
                } else changes.push_back({title, detail, {}});
                title = "✓ " + title;
            }
            rows.push_back({title, detail, {}});
        }
        if (rows.empty()) rows.push_back({tr("No user folders to import."), {}, {}});
        folder_comparison_->set_entries(std::move(rows));
        folder_comparison_->set_selected(index < 0 ? 0 : index, false);
        sync_folder_switch();
    }

    bool restoring_pins() const {
        return portable_ && desktop_section_->is_checked() && pin_mode_->selected() == RestorePins;
    }

    void sync_pin_actions() {
        int i = pin_comparison_->selected();
        bool active = restoring_pins() && i >= 0 && size_t(i) < pin_preview_.rows.size();
        int candidate = replacements_->selected();
        replace_pin_->set_enabled(active && candidate >= 0 && size_t(candidate) < replacement_ids_.size());
        skip_pin_->set_enabled(active && !pin_preview_.rows[i].target.empty());
        reset_pin_->set_enabled(active && !pin_preview_.used(pin_preview_.rows[i].original));
    }

    void preview_pins() {
        pin_mode_->set_enabled(portable_ && desktop_section_->is_checked());
        refresh_import_pins_->set_enabled(portable_);
        std::vector<ListEntry> rows, choices;
        int selected = pin_comparison_->selected();
        for (const auto &row : pin_preview_.rows) {
            auto title = row.original;
            if (row.target.empty()) title += polish_ui ? " → pomiń" : " → skip";
            else if (row.target != row.original) title += " → " + row.target;
            auto issue = pin_preview_.issues.find(row.target);
            if (issue != pin_preview_.issues.end()) {
                if (selected < 0) selected = int(rows.size());
                rows.push_back({"! " + title, issue_reason(issue->second), {}});
            } else {
                auto app = XdgRegistry::find_by_id(pin_preview_.menu, row.target);
                rows.push_back({title, app ? app->name : "", app ? app->icon : ""});
            }
        }
        if (rows.empty()) rows.push_back({tr("No pinned applications"), {}, {}});
        pin_comparison_->set_entries(std::move(rows));
        pin_comparison_->set_selected(std::max(0, selected), false);
        replacement_ids_.clear();
        if (restoring_pins()) for (const auto &app : pin_preview_.menu) {
            if (!pin_preview_.available.count(app.id) || pin_preview_.used(app.id)) continue;
            replacement_ids_.push_back(app.id);
            choices.push_back({app.name, app.id + ".desktop", app.icon});
        }
        replacements_->set_entries(std::move(choices));
        replacements_->set_selected(replacement_ids_.empty() ? -1 : 0, false);
        sync_pin_actions();
    }

    enum class PinAction { Replace, Skip, Reset };
    void change_pin(PinAction action) {
        int i = pin_comparison_->selected();
        if (!restoring_pins() || i < 0 || size_t(i) >= pin_preview_.rows.size()) return;
        auto &row = pin_preview_.rows[i];
        std::string id;
        if (action == PinAction::Reset) id = row.original;
        if (action == PinAction::Replace) {
            int index = replacements_->selected();
            if (index < 0 || size_t(index) >= replacement_ids_.size()) return;
            id = replacement_ids_[index];
        }
        if (!id.empty() && pin_preview_.used(id)) return;
        row.target = id;
        preview_preset();
    }

    void refresh_import_pins(const std::string &changed = {}) {
        pin_preview_.scan();
        for (size_t i = 0; i < pin_preview_.rows.size(); ++i)
            if (pin_preview_.rows[i].target == changed && !changed.empty()) pin_comparison_->set_selected(int(i), false);
        preview_preset();
    }

    bool zone_available() const {
        auto session = comparison_.source.session;
        return session_setting(&session, "TZ", comparison_.source.session.zone + 3);
    }

    bool look_available() const {
        const auto &look = comparison_.source.look;
        return std::any_of(themes_list_.begin(), themes_list_.end(), [&](const auto &t) { return t.id == look.theme; }) &&
               (look.wallpaper == "/-" || look.wallpaper == "auto" || !access(look.wallpaper.c_str(), R_OK));
    }

    void refresh_comparison() {
        if (!portable_ || saving_ || recovering()) return;
        if (!preset_file_.matches(preset_file_.base)) return set_status(tr(backup_changed), true);
        SettingsBackup::Comparison fresh;
        fresh.source = comparison_.source;
        fresh.associations = comparison_.associations;
        SettingsTransfer::Mime::Preview mime;
        FileSnapshot desktop;
        TerminalChoice emulator;
        if (!capture_comparison(preset_file_, fresh, mime, backup_screen_, desktop, emulator, bool(history_local_),
                                backup_preview_->source().embedded))
            return set_status(tr("Resolve pending edits or refresh the account comparison."), true);
        comparison_ = std::move(fresh);
        history_desktop_ = std::move(desktop);
        history_emulator_ = std::move(emulator);
        // Preserve decisions by identity, never by catalog position. Recheck
        // existing approvals rather than silently trusting a replaced binary.
        for (auto &row : mime.rows) {
            auto guard = reviewed_handlers_.find(row.mime);
            for (const auto &old : mime_preview_.rows)
                if (old.mime == row.mime && old.selected && row.changed && row.available &&
                    guard != reviewed_handlers_.end() && !guard->second.inspect(row, false)) row.selected = true;
        }
        mime_preview_ = std::move(mime);
        pin_preview_.scan();
        if (backup_screen_) {
            bool keep = include_screen_->is_checked();
            auto prior = reviewed_screen_;
            auto assignments = assignments_;
            set_screen_source(backup_screen_);
            assignments_ = std::move(assignments);
            include_screen_->set_checked(keep && prior && prior->available(modes_), false);
        }
        int index = shell_target_->selected();
        auto program = index > 0 && size_t(index) <= local_shells_.size() ? local_shells_[index - 1].path : std::string{};
        bool keep = include_shell_->is_checked();
        reset_shell_preview(backup_shell_);
        if (!index) shell_target_->set_selected(0, false);
        for (size_t i = 0; i < local_shells_.size(); ++i) if (program == local_shells_[i].path) {
            shell_target_->set_selected(int(i + 1), false);
            include_shell_->set_checked(keep, false);
        }
        refresh_calc_import();
        refresh_document_import();
        preview_preset();
        set_status(tr("Preview changed. Review the differences again."));
    }

    void show_comparison(bool select = false, bool extras = true) {
        using State = SettingsBackup::Difference;
        differences_only_->set_enabled(portable_);
        refresh_comparison_->set_enabled(portable_);
        conflicts_only_->set_enabled(portable_);
        if (!portable_) {
            overview_->set_entries({});
            return;
        }
        auto target = comparison_.source;
        const auto &disk = comparison_.account;
        if (target.look.wallpaper == "/-") target.look.wallpaper = disk.look.wallpaper;
        const auto &image = backup_preview_->source();
        if (image.embedded && !comparison_.identical_image) target.look.wallpaper = image.destination;
        int index = shell_target_->selected();
        bool mapped = index > 0 && size_t(index) <= local_shells_.size();
        target.term.shell = mapped ? local_shells_[index - 1].path : disk.term.shell;
        bool missing = false;
        if (pin_mode_->selected() == RestorePins) {
            std::vector<std::string> ids;
            for (const auto &row : pin_preview_.rows) if (!row.target.empty()) {
                if (!pin_preview_.available.count(row.target)) missing = true;
                ids.push_back(row.target);
            }
            target.look.has_pinned_apps = true;
            target.look.pinned_apps = join_csv(ids);
        } else if (pin_mode_->selected() == LocalPins) {
            target.look.has_pinned_apps = disk.look.has_pinned_apps;
            target.look.pinned_apps = disk.look.pinned_apps;
        }
        auto states = comparison_.classify(current_preset(), target);
        if (!zone_available()) states[SettingsPresets::Zone] = State::Absent;
        if (!look_available()) states[SettingsPresets::Look] = State::Remap;
        if (missing) states[SettingsBackup::desktop] = State::Remap;
        if (!mapped) states[SettingsBackup::shell] = backup_shell_.empty() ? State::Absent : State::Remap;
        std::vector<ListEntry> rows;
        auto add = [&](std::string title, State state, bool checked, std::string detail = {}) {
            if (conflicts_only_->is_checked() && (state == State::Same || state == State::Changed)) return;
            if (checked) title = "✓ " + title;
            rows.push_back({title, tr(SettingsBackup::states[size_t(state)]) + (detail.empty() ? "" : " · " + detail), {}});
        };
        auto section = [&](const char *title, State state, const std::shared_ptr<Switch> &toggle, bool optional = false,
                           std::string detail = {}) {
            if (select && (!optional || extras)) toggle->set_checked(state == State::Changed, false);
            add(tr(title), state, toggle->is_checked(), std::move(detail));
        };
        auto before = disk.fields(), after = target.fields();
        std::array<std::string, SettingsBackup::shell + 1> details;
        for (size_t i = 0; i < before.size(); ++i) {
            auto group = SettingsBackup::group(before[i]);
            if (before[i].value == after[i].value) continue;
            auto &text = details[group];
            if (!text.empty()) text += ", ";
            if (group <= SettingsPresets::Zone || group == SettingsBackup::shell)
                text += before[i].value + " → " + after[i].value;
            else text += tr(before[i].label);
        }
        for (size_t i = 0; i < sections_.size(); ++i)
            section(SettingsPresets::sections[i], states[i], sections_[i], false, details[i]);
        section("Desktop", states[SettingsBackup::desktop], desktop_section_, false, details[SettingsBackup::desktop]);
        section("Shell (new tabs)", states[SettingsBackup::shell], include_shell_, true,
                mapped ? details[SettingsBackup::shell] : backup_shell_);
        State display = State::Same;
        std::string detail;
        for (size_t i = 0; i < assignments_.size(); ++i) {
            auto target = screen_target(i);
            auto &src = backup_screen_->outputs[i];
            if (!detail.empty()) detail += ", ";
            detail += src.connector + " → " + (target ? target->name : tr("Unavailable"));
            if (!target || target->name != src.connector) display = State::Remap;
            else if (display == State::Same && std::none_of(comparison_.saved_modes.begin(), comparison_.saved_modes.end(),
                [&](auto &saved) { return same_mode(saved, *target); })) display = State::Changed;
        }
        if (!backup_screen_ || screen_profile_.path.empty() || !comparison_.display_readable) display = State::Absent;
        else if (!mode_key_.empty()) display = State::Conflict;
        section("Resolution", display, include_screen_, true, detail);
        auto current = history_emulator_.records.empty() ? std::string{} : history_emulator_.records.back();
        section("Default terminal", !history_local_ ? State::Absent : emulator_draft_ ? State::Conflict :
            current == history_local_->emulator ? State::Same : !history_local_->emulator.empty() &&
            !TerminalChoice::available(history_local_->emulator) ? State::Remap : State::Changed, include_emulator_, true);
        if (mime_preview_.rows.empty()) add(tr("Default apps"), State::Absent, false);
        for (auto &row : mime_preview_.rows) {
            State state = !row.available ? State::Remap : !row.valid ? State::Absent : app_drafts_.count(row.mime) ?
                State::Conflict : row.changed ? State::Changed : State::Same;
            if (select && extras) {
                row.selected = state == State::Changed;
                if (row.selected && reviewed_handlers_[row.mime].inspect(row, true)) {
                    row.selected = false;
                    state = State::Remap;
                }
            }
            add(tr("Default apps") + " · " + row.mime, state, row.selected,
                (row.current.empty() ? tr("Inherited") : row.current) + " → " + (row.target.empty() ? tr("Inherited") : row.target));
        }
        if (document_import_) for (auto &row : document_import_->rows)
            add(tr("Restore launcher pins") + " · " + row.path, SettingsBackup::Comparison::pin(row), row.include, tr(row.status));
        if (calc_import_) for (size_t i = 0; i < Calc::Native::Count; ++i) if (backup_calc_.contains(i))
            add(tr(Calc::labels[i]), SettingsBackup::Comparison::format(*calc_import_, backup_calc_, i),
                calc_accept_ & (1ULL << i), calc_difference(i));
        if (!comparison_.revisions.stable()) rows.insert(rows.begin(), ListEntry{tr(stale_comparison), {}, {}});
        if (rows.empty()) rows.push_back({tr("No conflicts"), {}, {}});
        overview_->set_entries(std::move(rows));
    }

    void preview_preset() {
        stage_preset_->set_enabled(false);
        show_comparison();
        update_shell_preview(shell_target_->selected());
        bool selectable_editor = backup_editor_ && editor_readable_ && !editor_draft_ && *backup_editor_ != editor_base_.values;
        include_editor_->set_enabled(selectable_editor);
        if (!selectable_editor) include_editor_->set_checked(false, false);
        bool selectable_viewer = backup_viewer_ && viewer_readable_ && !viewer_draft_ &&
            ViewerTransfer::Profile::encode(*backup_viewer_) != ViewerTransfer::Profile::encode(viewer_base_.values);
        include_viewer_->set_enabled(selectable_viewer);
        if (!selectable_viewer) include_viewer_->set_checked(false, false);
        viewer_summary_->set_text(viewer_draft_ ? tr("Staged") + ": " + viewer_label(viewer_draft_->desired) :
            !backup_viewer_ ? tr("No SzpontView defaults in this selection.") : !viewer_readable_ ? tr(viewer_error) :
            viewer_label(viewer_base_.values) + " → " + viewer_label(*backup_viewer_));
        preview_pins();
        if (comparison_.identical_image) include_wallpaper_->set_checked(false, false);
        include_wallpaper_->set_enabled(!comparison_.identical_image && !backup_preview_->source().destination.empty() &&
                                        sections_[SettingsPresets::Look]->is_checked());
        std::vector<ListEntry> rows;
        for (unsigned i = 0; i <= Desks::count; ++i) {
            auto &field = workspace_fields_[i];
            bool changed = backup_workspaces_ && workspace_readable_ && !workspace_draft_ &&
                           workspace_base_.differs(*backup_workspaces_, i);
            field->set_enabled(changed);
            if (!changed) field->set_checked(false, false);
            if (field->is_checked()) {
                rows.push_back({workspace_label(i), workspace_base_.values().field(i), {}});
                rows.push_back({workspace_label(i), "→ " + backup_workspaces_->field(i), {}});
            }
        }
        if (include_editor_->is_checked()) {
            rows.push_back({"SzpontEdit", editor_label(editor_base_.values), {}});
            rows.push_back({"SzpontEdit", "→ " + editor_label(*backup_editor_), {}});
        }
        if (include_viewer_->is_checked()) {
            rows.push_back({"SzpontView", viewer_label(viewer_base_.values), {}});
            rows.push_back({"SzpontView", "→ " + viewer_label(*backup_viewer_), {}});
        }
        auto emulator = history_emulator_.records.empty() ? std::string{} : history_emulator_.records.back();
        bool selectable = history_local_ && !emulator_draft_ && emulator != history_local_->emulator &&
                          (history_local_->emulator.empty() || TerminalChoice::available(history_local_->emulator));
        include_emulator_->set_enabled(selectable);
        if (!selectable) include_emulator_->set_checked(false, false);
        if (include_emulator_->is_checked()) {
            auto label = [](const std::string &path) { return path.empty() ? tr("System default") : path; };
            rows.push_back({tr("Default terminal"), label(emulator) + " → " + label(history_local_->emulator), {}});
        }
        preview_associations(rows);
        preview_bookmarks(rows);
        preview_assignments(rows);
        preview_startup(rows);
        preview_screen(rows);
        preview_folders(rows);
        SettingsPresets::Draft next;
        if (!preset_file_.base.filesystem) {
            differences_->set_entries({});
            return;
        }
        if (auto error = selected_draft(next)) {
            differences_->set_entries({{tr(error), {}, {}}});
            return;
        }
        auto current = current_preset();
        compared_draft_ = current.encode();
        compared_result_ = next.encode();
        // A reinstalled application may keep its ID. Let the user approve
        // the new entry even when the CSV in the staged draft is identical.
        if (restoring_pins()) for (const auto &row : pin_preview_.rows) {
            auto old = imported_pins_.entries.find(row.target);
            if (old != imported_pins_.entries.end() && !old->second.same(pin_preview_.available.at(row.target)))
                rows.push_back({row.target, pin_preview_.available.at(row.target).path, {}});
        }
        auto before = current.fields(), after = next.fields();
        // A replaced executable can have the same path as the staged shell.
        // Allow approving the fresh snapshot after re-opening the backup.
        if (auto program = selected_shell(); program && current.term.shell == program->path &&
            current.term.shell != saved_terminal_.shell) {
            auto old = imported_fields_.find(before.size() - 1);
            if (old != imported_fields_.end() && old->second.shell &&
                (!session_same_version(&old->second.shell->version, &program->version) ||
                 !session_same_version(&old->second.version, &preset_file_.base) ||
                 !session_same_version(&old->second.profile.base, &backup_profiles_[1].base)))
                rows.push_back({tr("Shell (new tabs)"), program->path, {}});
        }
        for (size_t i = 0; i < before.size(); ++i) {
            const auto &field = after[i];
            // selected_draft already merges the independently selected parts
            // of Appearance and the portable Terminal profile.
            if (before[i].value == field.value) continue;
            if (field.section != SettingsPresets::Look && !(portable_ && field.section == SettingsPresets::Terminal) &&
                !sections_[field.section]->is_checked()) continue;
            auto from = before[i].value.empty() ? "—" : before[i].value;
            auto to = field.value.empty() ? "—" : field.value;
            if (from.size() + to.size() > 52) {
                rows.push_back({tr(field.label) + " (1)", from, {}});
                rows.push_back({tr(field.label) + " (2)", "→ " + to, {}});
            } else rows.push_back({tr(field.label), from + " → " + to, {}});
        }
        stage_preset_->set_enabled(!rows.empty());
        if (rows.empty()) rows.push_back({tr("No differences in selected sections."), {}, {}});
        if (portable_) rows.insert(rows.begin(), ListEntry{tr("Settings backup"), preset_file_.path, {}});
        differences_->set_entries(std::move(rows));
    }

    void select_preset(const SettingsPresets::Store *store) {
        portable_ = false;
        comparison_ = {};
        clear_import_review();
        backup_keys_.reset();
        key_apps_.entries.clear();
        reset_sets({});
        backup_regions_.reset();
        backup_named_.reset();
        backup_documents_.reset();
        backup_calc_ = {};
        refresh_calc_import();
        refresh_document_import();
        refresh_named_import();
        refresh_region_import();
        backup_catalogs_ = {};
        for (auto app : Searches::apps) read_catalog(app);
        read_queries({});
        read_clips({});
        backup_bookmarks_.reset();
        backup_rules_.reset();
        selected_rules_.clear();
        read_bookmarks();
        backup_workspaces_.reset();
        history_local_.reset();
        reset_shell_preview({});
        pin_preview_ = {};
        local_pins_.reset();
        backup_preview_->set_embedded({});
        include_wallpaper_->set_checked(false, false);
        backup_dirs_.reset();
        mime_preview_ = {};
        backup_startup_.clear();
        startup_rows_.clear();
        cancel_import_->set_enabled(false);
        std::string name = selected_preset();
        preset_name_->set_text(name);
        preset_file_ = {};
        bool ready = !name.empty() && store && store->current(preset_generation_) && store->read(name, preset_file_);
        if (!ready) preset_file_ = {};
        SettingsPresets::Draft source;
        bool decoded = ready && !source.decode(preset_file_.data);
        // Independent preferences do not require the saved shell or time zone.
        bool valid = decoded || (ready && !source.decode_record(preset_file_.data));
        preview_preferences(valid ? source.editor : std::nullopt, valid ? source.viewer : std::nullopt);
        if (valid && source.shortcuts) {
            backup_keys_ = std::move(source.shortcuts);
            SettingsPins::Preview apps;
            apps.scan();
            key_apps_.entries = std::move(apps.available);
        }
        reset_key_preview();
        set_screen_source({}, decoded ? source.display : std::nullopt);
        reviewed_handlers_.clear();
        mime_comparison_->set_selected(-1, false);
        preset_mime_ = {};
        if (decoded || (ready && !source.decode_associations(preset_file_.data))) {
            preset_mime_.values = std::move(source.mime);
            if (!mime_preview_.read(preset_mime_.values)) {
                mime_preview_ = {};
                set_status(tr("Cannot read account associations."), true);
            } else if (!decoded && !backup_keys_ && !backup_editor_ && !backup_viewer_)
                set_status(tr("Only document associations can be restored from this preset."), true);
        }
        show_save_types(0);
        update_types_->set_enabled(decoded);
        rename_preset_->set_enabled(ready);
        delete_preset_->set_enabled(ready);
        preview_preset();
        if (!ready && !name.empty()) set_status(tr(SettingsPresets::io_error), true);
    }

    void reload_presets(std::string name, bool keep_backup = false) {
        SettingsPresets::Store store;
        preset_names_.clear();
        // Keep deletion available if a legacy directory exceeds the cap.
        bool ok = Named::open_store(store, true) && store.list(preset_names_, true);
        if (!ok) preset_names_.clear();
        preset_generation_ = ok ? store.generation : file_version_t{};
        std::vector<ListEntry> rows;
        int index = preset_names_.empty() ? -1 : 0;
        for (const auto &item : preset_names_) {
            if (item == name) index = int(rows.size());
            rows.push_back({item, {}, {}});
        }
        preset_list_->set_entries(std::move(rows));
        preset_list_->set_selected(keep_backup ? -1 : index, false);
        if (!keep_backup) select_preset(ok ? &store : nullptr);
        if (!ok) set_status(tr("Presets busy or recovery incomplete. Refresh to retry."), true);
    }

    void finish_preset(SettingsPresets::Result result, const std::string &name) {
        using SettingsPresets::Result;
        if (result == Result::Rejected) return set_status(tr(SettingsPresets::io_error), true);
        if (result == Result::Committed) set_status(tr(name.empty() ? "Preset deleted." : "Preset saved."));
        reload_presets(name);
        if (result == Result::Published)
            set_status(tr("Preset change published. Sync failed. Refresh to verify."), true);
        if (result == Result::Pending)
            set_status(tr("Preset change recorded. Refresh to finish recovery."), true);
    }

    bool capture_current(const DisplayMode &captured) const {
        // Never switch to a different output if the selection or monitor
        // changed between checking the box and publishing the preset.
        auto fresh = X11Backend::instance().display_modes();
        if (!mode_key_.empty()) {
            if (!imported_screen_ || !same_mode(captured, imported_screen_->target) ||
                std::none_of(fresh.begin(), fresh.end(), [this](const auto &m) {
                    return m.current && same_mode(m, imported_screen_->current);
                })) return false;
        } else if (!captured.current) return false;
        auto target = SettingsPresets::PresetDisplay::capture(captured).match(fresh);
        return target && target->current == captured.current && same_mode(*target, captured);
    }

    void show_preset_apps(int index) {
        const auto &types = XdgRegistry::document_types();
        preset_candidates_.clear();
        preset_candidates_version_ = {};
        int error = 0, selected = -1;
        std::vector<ListEntry> entries;
        if (index >= 0 && size_t(index) < types.size()) {
            const auto &type = types[index];
            auto apps = XdgRegistry::scan_applications(type, preset_candidates_version_, error);
            // Never pair a newly scanned version with stale Default apps rows.
            auto cached = app_versions_.find(type);
            if (cached != app_versions_.end() && (error || !preset_candidates_version_.same_association(cached->second))) {
                app_versions_.clear();
                displayed_mime_.clear();
                issues_.clear();
            }
            auto saved = preset_mime_.values.find(type);
            if (!error) for (auto &app : apps) {
                if (!SettingsTransfer::Mime::portable_id(app.id)) continue;
                if (saved != preset_mime_.values.end() && saved->second == app.id) selected = int(entries.size());
                entries.push_back({app.name, app.id + ".desktop", app.icon});
                preset_candidates_.push_back(std::move(app));
            }
        }
        if (entries.empty()) {
            auto message = error ? "Cannot read account associations." : "No compatible application installed";
            entries.push_back({tr(message), {}, {}});
        }
        preset_apps_->set_entries(std::move(entries));
        preset_apps_->set_enabled(!preset_candidates_.empty());
        preset_apps_->set_selected(selected, false);
    }

    void show_save_types(int index) {
        std::vector<ListEntry> rows;
        for (const auto &type : XdgRegistry::document_types()) {
            auto it = preset_mime_.values.find(type);
            auto detail = it == preset_mime_.values.end() ? tr("Excluded") :
                          it->second.empty() ? tr("Restore inheritance") : it->second + ".desktop";
            rows.push_back({type, detail, {}});
        }
        save_types_->set_entries(std::move(rows));
        save_types_->set_selected(index, false);
        show_preset_apps(index);
    }

    enum class TypeAction { Choose, Capture, Inherit, Exclude };
    void edit_save_type(TypeAction action) {
        int i = save_types_->selected();
        const auto &types = XdgRegistry::document_types();
        if (i < 0 || size_t(i) >= types.size()) return;
        const auto &type = types[i];
        if (action == TypeAction::Choose) {
            int candidate = preset_apps_->selected();
            if (candidate < 0 || size_t(candidate) >= preset_candidates_.size())
                return set_status(tr("Select an application for this preset."), true);
            if (auto error = preset_mime_.choose(type, preset_candidates_[candidate], preset_candidates_version_)) {
                show_preset_apps(i);
                return set_status(type + ": " + tr(error), true);
            }
        } else if (action == TypeAction::Capture) {
            if (auto error = preset_mime_.capture(type, app_drafts_, app_base_))
                return set_status(type + ": " + tr(error), true);
        } else {
            preset_mime_.forget(type);
            if (action == TypeAction::Inherit) preset_mime_.values[type].clear();
        }
        show_save_types(i);
        set_status({});
    }

    // Review the saved file, never unsaved edits in the preset editor. Do not
    // leave a partial selection if any member of the switch is unavailable.
    bool preview_preset_types() {
        SettingsPresets::Draft saved;
        SettingsTransfer::Mime::Preview next;
        if (portable_) return false;
        reviewed_handlers_.clear();
        if (!preset_file_.matches(preset_file_.base) || saved.decode_associations(preset_file_.data) ||
            !next.read(saved.mime)) {
            for (auto &row : mime_preview_.rows) row.selected = false;
            preview_preset();
            set_status(tr(Trial::conflict), true);
            return false;
        }
        mime_preview_ = std::move(next);
        for (auto &row : mime_preview_.rows) {
            const char *error = nullptr;
            if (app_drafts_.count(row.mime)) error = "Apply or discard the pending edit first.";
            else if (!row.valid) error = "Repair in Default apps first.";
            else if (!row.available) error = "Unavailable or incompatible application";
            else if (row.changed) error = reviewed_handlers_[row.mime].inspect(row, true);
            if (error) {
                reviewed_handlers_.clear();
                preview_preset();
                set_status(row.mime + ": " + tr(error), true);
                return false;
            }
        }
        for (auto &row : mime_preview_.rows) row.selected = row.changed;
        set_status(selected_preset() + ": " + tr("MIME types: ") + std::to_string(reviewed_handlers_.size()));
        return true;
    }

    void update_preset_types() {
        using namespace SettingsPresets;
        Draft draft, checked;
        if (portable_ || draft.decode(preset_file_.data)) return set_status(tr(invalid), true);
        draft.mime = preset_mime_.values;
        auto bytes = draft.encode();
        if (checked.decode(bytes)) return set_status(tr(invalid), true);
        auto name = selected_preset();
        Result result;
        {
            Store store;
            if (!Named::open_store(store, false)) return set_status(tr(io_error), true);
            if (!preset_mime_.current(app_drafts_)) return set_status(tr(Trial::conflict), true);
            result = store.update(name, preset_file_, bytes, preset_generation_);
        }
        finish_preset(result, name);
    }

    void save_preset(bool rename) {
        auto name = trim(preset_name_->text());
        if (!SettingsPresets::valid_name(name)) return set_status(tr("Enter a valid preset name (1–64 bytes)."), true);
        if (std::find(preset_names_.begin(), preset_names_.end(), name) != preset_names_.end())
            return set_status(tr("Preset name already in use."), true);
        SettingsPresets::Result result;
        {
            SettingsPresets::Store store;
            if (!Named::open_store(store, true)) return set_status(tr("Presets busy or recovery incomplete. Refresh to retry."), true);
            if (!store.current(preset_generation_)) return set_status(tr(SettingsPresets::io_error), true);
            if (rename) {
                result = store.move(preset_file_, name, false, preset_generation_);
            } else {
                if (preset_names_.size() >= 256) return set_status(tr("Preset limit reached."), true);
                auto draft = current_preset();
                if (!preset_mime_.current(app_drafts_)) return set_status(tr(Trial::conflict), true);
                draft.mime = preset_mime_.values;
                EditorTransfer::Snapshot editor;
                ViewerTransfer::Profile viewer;
                if (save_editor_->is_checked()) {
                    if (!EditorTransfer::capture(editor)) return set_status(tr(editor_error), true);
                    draft.editor = editor.values;
                }
                if (save_viewer_->is_checked()) {
                    if (!ViewerTransfer::capture(viewer)) return set_status(tr(viewer_error), true);
                    draft.viewer = viewer.values;
                }
                Bindings::Snapshot keys;
                if (save_keys_->is_checked()) {
                    if (shortcut_timer_) return set_status(tr(keys_changed), true);
                    if (shortcut_draft_) {
                        if (!shortcut_draft_->current()) return set_status(tr("Shortcut or application changed. Review and retry."), true);
                        keys = shortcut_draft_->base;
                        draft.shortcuts = shortcut_draft_->desired;
                    } else {
                        if (!keys.capture()) return set_status(tr("Shortcut profile unreadable. Restore defaults to repair it."), true);
                        draft.shortcuts = keys.profile;
                    }
                }
                if (save_screen_->is_checked()) {
                    if (!preset_capture_ || !capture_current(*preset_capture_))
                        return set_status(tr("Display changed. Select the mode again or exclude it."), true);
                    draft.display = SettingsPresets::PresetDisplay::capture(*preset_capture_);
                }
                auto bytes = draft.encode();
                SettingsPresets::Draft check;
                if (auto error = decode_preset(bytes, check)) return set_status(tr(error), true);
                if (wallpaper_edited_ && !wall_preview_->valid()) return set_status(tr("Invalid or changed image"), true);
                if (check.look.wallpaper.find(wallpaper_directory() + "/import-") == 0 &&
                    access(check.look.wallpaper.c_str(), R_OK)) return set_status(tr("Invalid or changed image"), true);
                if (draft.shortcuts && !keys.matches()) return set_status(tr(keys_changed), true);
                if (draft.editor && !editor.matches()) return set_status(tr(editor_error), true);
                if (draft.viewer && !ViewerTransfer::matches(viewer)) return set_status(tr(viewer_error), true);
                result = store.create(name, bytes, preset_generation_);
            }
        }
        finish_preset(result, name);
    }

    void load_preset() {
        using namespace SettingsPresets;
        std::optional<WorkspaceImport> workspaces;
        bool unchanged = false;
        if (portable_) {
            unchanged = preset_file_.matches(preset_file_.base);
            if (!unchanged) {
                stage_preset_->set_enabled(false);
                return set_status(tr(backup_changed), true);
            }
            if (!comparison_.revisions.stable()) return set_status(tr(stale_comparison), true);
            if (!validate_startup_preview()) return;
            if (!selected_rules_.empty()) {
                PlacementStore::RuleSnapshot now;
                if (!backup_rules_ || !PlacementStore::read_rules(now) || now.directory != preview_rules_.directory ||
                    (!rule_edit_.changes.empty() && rule_edit_.base.directory != now.directory))
                    return set_status(tr(rule_error), true);
                for (const auto &[id, target] : selected_rules_)
                    if (rule_edit_.changes.count(id) || Rules::get(now.values, id) != Rules::get(preview_rules_.values, id))
                        return set_status(tr(rule_error), true);
            }
            if (include_bookmarks_->is_checked()) {
                auto map = bookmark_mapping(dirs_path_, selector_path_);
                if (!backup_bookmarks_ || bookmark_draft_ || !bookmarks_readable_ || !bookmark_plan_.matches(map))
                    return set_status(tr(bookmark_error), true);
                for (int i = 0; i < DirCount; ++i) {
                    const auto &folder = folder_rows_[i];
                    map.roots[i] = expand_dir(folder.selected ? folder.target.value : dir_boxes_[i]->text());
                }
                for (const auto &row : bookmark_plan_.rows)
                    if (row.selected && map.resolve(row.source.location) != row.target.path)
                        return set_status(tr("Apply folder changes first, then reopen the bookmark preview."), true);
            }
            for (unsigned i = 0; i <= Desks::count; ++i) {
                if (!workspace_fields_[i]->is_checked()) continue;
                if (!backup_workspaces_ || workspace_draft_ || !workspace_readable_ || !workspace_base_.matches())
                    return set_status(tr(workspace_error), true);
                if (!workspaces) workspaces = WorkspaceImport{workspace_base_, workspace_base_.values(),
                    {{}, preset_file_.path, preset_file_.base, workspace_base_.file}};
                if (!workspaces->desired.set(i, backup_workspaces_->field(i))) return set_status(tr(SettingsTransfer::invalid), true);
            }
            if (include_emulator_->is_checked() && (!history_local_ || emulator_draft_ ||
                !history_desktop_.matches(history_desktop_.base) || (!history_local_->emulator.empty() &&
                !TerminalChoice::available(history_local_->emulator)))) return set_status(tr(profile_changed), true);
            if (restoring_pins()) {
                auto changed = pin_preview_.guard().changed();
                if (!changed.empty()) {
                    refresh_import_pins(changed);
                    return set_status(changed + ": " + tr("Preview changed. Review the differences again."), true);
                }
            }
            if (backup_dirs_) for (int i = 0; i < DirCount; ++i) {
                auto &row = folder_rows_[i];
                if (!row.selected) continue;
                if (!folder_editable(i) || !folder_profile_.matches(folder_profile_.base) ||
                    !folder_selector_.matches(folder_selector_.base)) return set_status(tr(profile_changed), true);
                if (!row.target.matches()) {
                    row.selected = false;
                    row.target.identity = {};
                    preview_preset();
                    return set_status(tr(field_names[DocumentsDir + i]) + ": " + tr(folder_error), true);
                }
            }
        } else {
            Store store;
            unchanged = Named::open_store(store, false) && store.current(preset_generation_) &&
                        store.path(selected_preset()) == preset_file_.path && preset_file_.matches(preset_file_.base);
        }
        Draft next;
        if (auto error = selected_draft(next)) return set_status(tr(error), true);
        if (!unchanged || compared_draft_ != current_preset().encode() || compared_result_ != next.encode()) {
            if (portable_) preview_preset();
            else reload_presets(selected_preset());
            return set_status(tr("Preview changed. Review the differences again."), true);
        }
        if (include_editor_->is_checked() && (!backup_editor_ || editor_draft_ || !editor_readable_ ||
            !editor_base_.matches())) return set_status(tr(editor_error), true);
        if (include_viewer_->is_checked() && (!backup_viewer_ || viewer_draft_ || !viewer_readable_ ||
            !ViewerTransfer::matches(viewer_base_))) return set_status(tr(viewer_error), true);
        for (auto &row : mime_preview_.rows) {
            if (!row.selected) continue;
            auto handler = reviewed_handlers_.find(row.mime);
            if (handler == reviewed_handlers_.end() || app_drafts_.count(row.mime) ||
                (!portable_ && (!next.mime.count(row.mime) || next.mime.at(row.mime) != row.target)) ||
                !mime_preview_.profile.matches(mime_preview_.profile.base))
                return set_status(row.mime + ": " + tr(Trial::conflict), true);
            if (auto error = handler->second.inspect(row, false)) {
                if (portable_) row.selected = false;
                else {
                    for (auto &other : mime_preview_.rows) other.selected = false;
                    reviewed_handlers_.clear();
                }
                preview_preset();
                return set_status(row.mime + ": " + tr(error), true);
            }
        }
        if (portable_ && (!comparison_.revisions.stable() || !preset_file_.matches(preset_file_.base)))
            return set_status(tr(stale_comparison), true);
        auto before = current_preset().fields();
        // Only change the form. Retain the original baselines for three-way
        // merges and let Apply perform validation, journal and activation.
        if (backup_screen_ && include_screen_->is_checked()) {
            auto fresh = X11Backend::instance().display_modes();
            if (!reviewed_screen_ || !mode_key_.empty() || !reviewed_screen_->available(fresh)) {
                include_screen_->set_checked(false, false);
                refresh_modes();
                preview_preset();
                return set_status(tr("Preview changed. Review the differences again."), true);
            }
            if (!screen_profile_.matches(screen_profile_.base)) return set_status(tr(profile_changed), true);
            mode_key_ = reviewed_screen_->target.key;
            imported_screen_ = reviewed_screen_;
            refresh_modes();
        }
        if (backup_dirs_) for (int i = 0; i < DirCount; ++i) {
            auto &row = folder_rows_[i];
            if (!row.selected) continue;
            dir_boxes_[i]->set_text(row.target.value);
            imported_dirs_[i] = {row.target, {row.target.value, preset_file_.path, preset_file_.base, folder_profile_},
                                 folder_selector_.base};
            row.selected = false;
            dirs_page_->update();
        }
        for (const auto &[id, target] : selected_rules_) {
            rule_edit_.set(preview_rules_, id, target);
            rule_edit_.sources[id] = {preset_file_.path, preset_file_.base};
        }
        selected_rules_.clear();
        if (include_bookmarks_->is_checked()) {
            bookmark_draft_ = BookmarkImport{bookmark_plan_, {{}, preset_file_.path, preset_file_.base, bookmark_plan_.base.file}};
            auto recipe = import_recipe();
            recipe.version(bookmark_plan_.base.file.base);
            recipe.number(bookmark_plan_.replace);
            for (const auto &row : bookmark_plan_.rows) {
                recipe.number(row.selected);
                if (row.selected) recipe.folder(row.target.path, row.target.identity);
            }
            bookmark_draft_->guard.recipe = std::move(recipe.bytes);
            review_imports_.erase(DirectoryPlaces);
        }
        if (include_editor_->is_checked()) {
            editor_draft_ = EditorImport{editor_base_, *backup_editor_, {{}, preset_file_.path, preset_file_.base, editor_base_.file}};
            if (!portable_) editor_draft_->guard.preset_name = selected_preset();
        }
        if (workspaces) workspace_draft_ = std::move(workspaces);
        if (include_viewer_->is_checked()) {
            FileSnapshot profile;
            profile.path = ViewerTransfer::path();
            profile.base = viewer_base_.version;
            viewer_draft_ = ViewerImport{viewer_base_, *backup_viewer_, {{}, preset_file_.path, preset_file_.base, profile}};
            if (!portable_) viewer_draft_->guard.preset_name = selected_preset();
        }
        if (include_emulator_->is_checked()) {
            emulator_base_ = history_emulator_;
            emulator_draft_ = history_local_->emulator;
            imported_emulator_ = ImportField{*emulator_draft_, preset_file_.path, preset_file_.base, history_desktop_};
            show_emulators();
        }
        for (auto &row : mime_preview_.rows) {
            if (!row.selected) continue;
            invalidate_trials(row.mime);
            if (!row.target.empty()) {
                const auto &handler = reviewed_handlers_.at(row.mime);
                selected_handlers_[row.mime] = handler.app;
                tested_handlers_[row.mime] = handler.approval;
            }
            app_base_[row.mime] = row.version;
            if (row.valid && row.current.empty()) inherited_base_[row.mime] = row.effective;
            app_drafts_[row.mime] = row.target;
            imported_apps_[row.mime] = {row.target, preset_file_.path, preset_file_.base, mime_preview_.profile};
            if (!portable_) imported_apps_[row.mime].preset_name = selected_preset();
            row.selected = false;
        }
        for (auto &row : startup_rows_) {
            if (!row.selected) continue;
            auto it = std::find_if(startup_entries_.begin(), startup_entries_.end(),
                                   [&](const auto &entry) { return entry.app.id == row.id; });
            if (it == startup_entries_.end()) startup_entries_.push_back(*row.base);
            else *it = *row.base;
            startup_drafts_[row.id] = row.preference();
            imported_startup_[row.id] = row.guard;
            row.selected = false;
        }
        if (!startup_rows_.empty()) show_startup_list();
        if (sections_[Language]->is_checked()) strcpy(pending_region_.lang, next.session.lang);
        if (sections_[SettingsPresets::Layout]->is_checked()) strcpy(pending_region_.layout, next.session.layout);
        if (sections_[Zone]->is_checked()) strcpy(pending_region_.zone, next.session.zone);
        if (sections_[SettingsPresets::Input]->is_checked()) {
            pending_region_.input = next.session.input;
            pending_region_.dpms_minutes = next.session.dpms_minutes;
            sync_display_input();
        }
        sync_region();
        region_dirty_ = session_difference(&saved_region_, &pending_region_) & (SESSION_LANG | SESSION_LAYOUT | SESSION_ZONE);
        if (portable_ && desktop_section_->is_checked()) {
            if (!local_pins_) local_pins_ = pending_app_;
            if (restoring_pins()) imported_pins_ = pin_preview_.guard();
            else if (pin_mode_->selected() == InheritPins) imported_pins_ = {};
        }
        if (!(pending_app_ == next.look)) {
            bool same_image = pending_app_.wallpaper == next.look.wallpaper;
            bool copy = wall_copy_->is_checked(), edited = wallpaper_edited_;
            pending_app_ = next.look;
            if (!same_image && backup_preview_->source().embedded &&
                pending_app_.wallpaper == backup_preview_->source().destination)
                wall_preview_->set_embedded(backup_preview_->source());
            sync_appearance();
            if (same_image) wall_copy_->set_checked(copy, false);
            wallpaper_edited_ = same_image ? edited : pending_app_.wallpaper != displayed_app_.wallpaper;
            mark_dirty();
        }
        if (sections_[Terminal]->is_checked() || selected_shell()) {
            terminal_.load(next.term);
            preview_terminal();
        }
        auto after = current_preset().fields();
        for (size_t i = 0; i < after.size(); ++i) {
            if (before[i].value == after[i].value) continue;
            if (!portable_) imported_fields_.erase(i);
            else {
                auto section = after[i].section;
                const auto &profile = backup_profiles_[section == SettingsPresets::Look ? 0 : section == Terminal ? 1 : 2];
                imported_fields_[i] = {after[i].value, preset_file_.path, preset_file_.base, profile};
            }
        }
        // The final field in SzpontPreset/1 is the shell. Retain its exact
        // local executable even when the preview is closed before Apply.
        if (auto program = selected_shell(); program && next.term.shell != saved_terminal_.shell)
            imported_fields_[after.size() - 1] = {program->path, preset_file_.path, preset_file_.base,
                                                  backup_profiles_[1], *program, bool(history_local_)};
        mark_dirty(false);
        preview_preset();
        if ((bookmark_draft_ || editor_draft_ || viewer_draft_) && !flush_draft()) return;
        set_status(tr("Sections loaded. Click Apply to save all drafts."));
    }

    Calc::Snapshot calc_export_;
    Calc::Section backup_calc_;
    std::optional<Calc::Snapshot> calc_import_;
    uint64_t calc_marks_{}, calc_accept_{};
    std::shared_ptr<ListBox> calc_exports_{std::make_shared<ListBox>()}, calc_rows_{std::make_shared<ListBox>()};

    static std::string calc_description(const std::optional<Calc::Native::Format> &format) {
        if (!format) return tr("Default");
        std::string text = format->encoding == CalcDocument::TextEncoding::Auto ? tr("Automatic") :
                           CalcDocument::encoding_name(format->encoding);
        if (format->bom) text += " + BOM";
        if (format->column) text += std::string(" · [") + format->column + "]";
        if (format->point) text += std::string(" · 1") + format->point + "25";
        return text;
    }

    std::string calc_difference(size_t i) const {
        return calc_description(calc_import_->values[i]) + " → " + calc_description(backup_calc_.values[i]);
    }

    void show_calc_export(int index, bool reload) {
        if (reload) {
            calc_marks_ = 0;
            if (!calc_export_.capture()) calc_export_ = {};
        }
        std::vector<ListEntry> rows;
        for (size_t i = 0; i < Calc::Native::Count; ++i)
            rows.push_back({tr(calc_marks_ & (1ULL << i) ? "Included" : "Excluded") + " · " + tr(Calc::labels[i]),
                            calc_description(calc_export_.values[i]), {}});
        calc_exports_->set_entries(std::move(rows));
        calc_exports_->set_selected(index, false);
    }

    void show_calc_import(int index) {
        std::vector<ListEntry> rows;
        if (calc_import_) for (size_t i = 0; i < Calc::Native::Count; ++i) {
            auto state = SettingsBackup::Comparison::format(*calc_import_, backup_calc_, i);
            auto status = state == SettingsBackup::Difference::Conflict ? "Profile conflict" : SettingsBackup::states[size_t(state)];
            rows.push_back({tr(calc_accept_ & (1ULL << i) ? "Included" : "Keep local") + " · " + tr(Calc::labels[i]) + " · " + tr(status),
                            backup_calc_.contains(i) ? calc_difference(i) : "", {}});
        }
        if (rows.empty()) rows.push_back({tr(backup_calc_ ? Calc::changed : "No SzpontCalc profiles in backup."), {}, {}});
        calc_rows_->set_entries(std::move(rows));
        calc_rows_->set_selected(index, false);
    }

    void refresh_calc_import() {
        calc_accept_ = 0;
        calc_import_.reset();
        if (backup_calc_ && preset_file_.matches(preset_file_.base) && !calc_import_.emplace().capture()) calc_import_.reset();
        show_calc_import(0);
    }

    void apply_calc_import() {
        if (!calc_accept_ || !calc_import_ || !portable_ || saving_ || recovering() || pending_mode_) return;
        auto &base = *calc_import_;
        auto current = [&] { return base.matches() && preset_file_.matches(preset_file_.base); };
        if (!current()) return set_status(tr(Calc::changed), true);
        SettingsPresets::Draft prior{saved_region_, displayed_app_, saved_terminal_}, checked;
        SettingsHistory::Local local;
        local.shell = prior.term.shell;
        if (!SettingsTransfer::artwork(prior.look.wallpaper)) local.wallpaper = prior.look.wallpaper;
        // Only touched slots belong in this undo point, including absent ones.
        auto bytes = SettingsTransfer::encode(prior, {}, {}, {}, {}, {}, false, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {},
                                              {base.values, calc_accept_});
        SettingsHistory::Store history;
        auto result = Calc::Native::update([&](auto &profiles) {
            if (!current() || profiles != base.values || (calc_accept_ & ~backup_calc_.mask)) return false;
            for (size_t i = 0; i < Calc::Native::Count; ++i)
                if (calc_accept_ & (1ULL << i)) profiles[i] = backup_calc_.values[i];
            return true;
        }, [&](const std::string &path, int) {
            bool ready = path == base.path && current() && !SettingsTransfer::decode(bytes, prior, checked) &&
                history.stage(local, bytes, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &preset_file_) &&
                history.ready() && current();
            return history.finish(ready) && ready && current();
        });
        refresh_history();
        refresh_calc_import();
        show_calc_export(0, true);
        show_comparison();
        set_status(tr(result == ProfileSave::Saved ? "SzpontCalc profiles saved. Use Restore points to undo." :
                      result == ProfileSave::Conflict ? Calc::changed : Regions::failed), result != ProfileSave::Saved);
    }

    template<class Item>
    static std::string position_text(const Item &item) {
        if (!item.line) return {};
        return " · " + std::to_string(item.line) + ":" + std::to_string(item.column) + " " +
               (item.encoding.empty() ? tr("Automatic") : item.encoding);
    }

    DocPins::Snapshot document_export_;
    std::vector<bool> document_marks_;
    DocPins::Section backup_documents_;
    std::optional<DocPins::Plan> document_import_;
    std::shared_ptr<Switch> export_documents_{std::make_shared<Switch>("", false)},
                            export_positions_{std::make_shared<Switch>("", true)},
                            replace_documents_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> document_exports_{std::make_shared<ListBox>()}, document_rows_{std::make_shared<ListBox>()},
                             document_result_{std::make_shared<ListBox>()};

    void show_document_export(int index) {
        std::vector<ListEntry> rows;
        for (size_t i = 0; i < document_marks_.size(); ++i) {
            auto &e = document_export_.pins.entries[i];
            rows.push_back({tr(document_marks_[i] ? "Included" : "Excluded") + " · " + e.label +
                (export_positions_->is_checked() ? position_text(e.file) : ""), e.file.path, {}});
        }
        document_exports_->set_entries(std::move(rows));
        document_exports_->set_selected(index, false);
    }

    void reset_document_export(bool enabled) {
        if (enabled && (!document_export_.capture() || document_export_.pins.entries.empty())) {
            enabled = false;
            set_status(tr("No readable launcher pins."), true);
        }
        if (!enabled) document_export_ = {};
        document_marks_.assign(document_export_.pins.entries.size(), false);
        export_documents_->set_checked(enabled, false);
        show_document_export(enabled ? 0 : -1);
    }

    // Picker sets may have several hits for one file. Cycle only through
    // positions approved for the same local revision, never by path alone.
    void choose_pin_position() {
        size_t i = document_exports_->selected();
        if (i >= document_marks_.size()) return;
        auto &pin = document_export_.pins.entries[i];
        auto now = DocPins::Pins::inspect(pin.file.path);
        Sets::Snapshot sets;
        if (!now || pin.folder || !now->matches(pin) || !document_export_.matches() || !sets.capture())
            return set_status(tr(DocPins::changed), true);
        std::vector<FilePicker::OpenPosition> options;
        for (auto &[name, docs] : sets.profile.sets) for (auto &doc : docs) {
            if (doc.path != pin.file.path || !session_same_version(&doc.approved.file.object, &now->file.version)) continue;
            for (auto &hit : doc.positions) options.push_back(hit);
        }
        if (options.empty()) return set_status(tr("No verified positions in document sets."), true);
        auto &file = pin.file;
        auto it = std::find_if(options.begin(), options.end(), [&](auto &hit) {
            return file.line == hit.line && file.column == hit.column && file.encoding == (hit.automatic ? "" : hit.encoding);
        });
        if (it == options.end() || ++it == options.end()) it = options.begin();
        file = now->file;
        file.line = it->line;
        file.column = it->column;
        file.encoding = it->automatic ? "" : it->encoding;
        file.versioned_position = true;
        export_positions_->set_checked(true, false);
        document_marks_[i] = true;
        show_document_export(i);
    }

    void show_document_import(int index) {
        std::vector<ListEntry> rows, result;
        if (document_import_) {
            for (size_t i = 0; i < document_import_->rows.size(); ++i) {
                const auto &row = document_import_->rows[i];
                const auto &r = (*backup_documents_)[i];
                auto label = tr(row.include ? "Included" : "Excluded") + " · " + tr(row.status) + " · " +
                    tr(r.folder ? "Folder" : "Document") + " #" + std::to_string(i + 1) + " " + r.label;
                label += position_text(r);
                if (row.keep_label) label = tr("Keep local label") + " · " + label;
                if (r.has_positions && row.target && (r.line || row.position_conflict))
                    label = tr(row.use_position ? "Use backup position" : "Keep local position") + " · " + label;
                rows.push_back({label, row.local.empty() ? row.path : row.path + " · " + row.local + position_text(row.previous->file), {}});
            }
            for (auto &e : document_import_->result(replace_documents_->is_checked()))
                result.push_back({"#" + std::to_string(result.size() + 1) + " " + e.label + position_text(e.file), e.file.path, {}});
        }
        if (rows.empty()) rows.push_back({tr(!backup_documents_ ? "No launcher pins in backup." :
            !document_import_ ? DocPins::changed : "Empty pin list"), {}, {}});
        document_rows_->set_entries(std::move(rows));
        document_rows_->set_selected(index, false);
        document_result_->set_entries(std::move(result));
    }

    void refresh_document_import() {
        document_import_.reset();
        replace_documents_->set_checked(false, false);
        if (backup_documents_ && preset_file_.matches(preset_file_.base) &&
            !document_import_.emplace().preview(*backup_documents_)) document_import_.reset();
        show_document_import(0);
    }

    void apply_document_import(bool confirmed) {
        if (saving_ || recovering() || pending_mode_ || !portable_ || !document_import_ || !backup_documents_ ||
            !document_import_->current(preset_file_)) return set_status(tr(DocPins::changed), true);
        auto &plan = *document_import_;
        bool replace = replace_documents_->is_checked();
        auto next = plan.result(replace);
        if (next.size() > DocPins::Pins::limit) return set_status(tr("Too many launcher pins (maximum 64)."), true);
        if (next == plan.base.pins.entries || (next.empty() && (!history_local_ || !backup_documents_->empty())))
            return set_status(tr("Select launcher pins first."), true);
        if (!confirmed) {
            auto message = tr(replace ? "Replace" : "Merge") + ": " + std::to_string(plan.base.pins.entries.size()) +
                " → " + std::to_string(next.size()) + "\n" + tr("Only the previewed list will be saved. Files stay in place.");
            return mode_dialog_->present(tr("Restore launcher pins"), message, tr("Apply"), [this] { apply_document_import(true); });
        }
        SettingsPresets::Draft prior{saved_region_, displayed_app_, saved_terminal_}, checked;
        SettingsHistory::Local local;
        local.shell = prior.term.shell;
        if (!SettingsTransfer::artwork(prior.look.wallpaper)) local.wallpaper = prior.look.wallpaper;
        auto bytes = SettingsTransfer::encode(prior, {}, {}, {}, {}, {}, false, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, plan.base.portable());
        SettingsHistory::Store history;
        bool checkpoint_failed = false;
        auto saved = plan.publish(preset_file_, std::move(next), [&] {
            bool ready = !SettingsTransfer::decode(bytes, prior, checked) &&
                history.stage(local, bytes, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &preset_file_, &plan.base) &&
                history.ready() && plan.current(preset_file_);
            checkpoint_failed = !history.finish(ready) || !ready;
            return !checkpoint_failed;
        });
        reset_document_export(false);
        refresh_history();
        refresh_document_import();
        show_comparison();
        if (checkpoint_failed) return set_status(tr("Cannot create a verified restore point. Settings not saved."), true);
        if (saved == ProfileSave::PublishedUnsynced || saved == ProfileSave::Indeterminate)
            return set_status(tr("Check launcher pins and restore history. Sync not confirmed."), true);
        set_status(tr(saved == ProfileSave::Saved ? "Launcher pins saved. Use Restore points to undo." : DocPins::changed),
                   saved != ProfileSave::Saved);
    }

    Named::Snapshot named_export_;
    std::set<std::string> named_marks_;
    Named::Section backup_named_;
    std::optional<Named::Plan> named_import_;
    std::shared_ptr<Switch> export_named_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> named_exports_{std::make_shared<ListBox>()}, named_rows_{std::make_shared<ListBox>()},
                             named_details_{std::make_shared<ListBox>()};
    std::shared_ptr<TextBox> named_target_{std::make_shared<TextBox>()};
    std::shared_ptr<Button> named_add_{button("Include")}, named_replace_{button("Replace")};

    void show_named_export(int index) {
        std::vector<ListEntry> rows;
        for (const auto &[name, data] : named_export_.profiles) {
            std::vector<std::string> fields;
            EditorTransfer::Section editor;
            ViewerTransfer::Section viewer;
            if (!SettingsPresets::parse_fields(data, fields, nullptr, nullptr, &editor, &viewer)) continue;
            auto state = named_marks_.count(name) ? "Included" : "Excluded";
            auto apps = std::string(editor ? "SzpontEdit · " : "") + (viewer ? "SzpontView · " : "");
            rows.push_back({tr(state) + " · " + name, apps + fields[10] + " · " + fields[28] + " · " + fields[13], {}});
        }
        named_exports_->set_entries(std::move(rows));
        named_exports_->set_selected(index, false);
    }
    void reset_named_export(bool enabled) {
        named_marks_.clear();
        if (enabled && (!named_export_.capture() || named_export_.profiles.empty())) {
            enabled = false;
            set_status(tr("No readable session presets."), true);
        }
        if (!enabled) named_export_ = {};
        export_named_->set_checked(enabled, false);
        show_named_export(enabled ? 0 : -1);
    }
    void select_named_import(size_t index) {
        named_target_->clear();
        std::vector<ListEntry> details;
        bool collision = false, remove = false, available = false;
        if (named_import_ && index < named_import_->rows.size()) {
            const auto &row = named_import_->rows[index];
            const auto &local = named_import_->base.profiles;
            collision = local.count(row.name);
            remove = row.remove;
            available = !row.missing;
            if (row.name != row.target) named_target_->set_text(row.target);
            std::vector<std::string> before, after;
            XdgRegistry::Choices old_apps, new_apps;
            Bindings::Section old_keys, new_keys;
            EditorTransfer::Section old_editor, new_editor;
            ViewerTransfer::Section old_viewer, new_viewer;
            if (collision) SettingsPresets::parse_fields(local.at(row.name), before, &old_apps, &old_keys, &old_editor, &old_viewer);
            if (!remove) SettingsPresets::parse_fields(backup_named_->at(row.name), after, &new_apps, &new_keys, &new_editor, &new_viewer);
            auto compare = [&](std::string label, std::string a, std::string b) {
                if (a.empty()) a = "—";
                if (b.empty()) b = "—";
                details.push_back({label, a == b ? a : a + " → " + b, {}});
            };
            auto labels = current_preset().fields();
            if (old_editor || new_editor) compare("SzpontEdit", old_editor ? editor_label(*old_editor) : "",
                                                 new_editor ? editor_label(*new_editor) : "");
            if (old_viewer || new_viewer) compare("SzpontView", old_viewer ? viewer_label(*old_viewer) : "",
                                                 new_viewer ? viewer_label(*new_viewer) : "");
            if (old_keys || new_keys) for (size_t i = 0; i < std::size(Keys::definitions); ++i)
                compare(tr(Keys::definitions[i].label), old_keys ? SettingsDraft::Shortcuts::field(*old_keys, i) : "",
                        new_keys ? SettingsDraft::Shortcuts::field(*new_keys, i) : "");
            for (size_t i = 0; i < labels.size(); ++i)
                compare(tr(labels[i].label), collision ? before[i + 1] : "", remove ? "" : after[i + 1]);
            if (before.size() == 37 || after.size() == 37) {
                static constexpr const char *mode[] = {"Connector", "Width", "Height", "Refresh (mHz)", "Monitor", "Topology", "Mode key"};
                for (size_t i = 0; i < 7; ++i)
                    compare(tr(mode[i]), before.size() == 37 ? before[29 + i] : "", after.size() == 37 ? after[29 + i] : "");
            }
            for (const auto &type : XdgRegistry::document_types()) if (old_apps.count(type) || new_apps.count(type)) {
                auto handler = [&](const auto &apps) -> std::string {
                    return !apps.count(type) ? "" : apps.at(type).empty() ? tr("Inherit") : apps.at(type);
                };
                compare(type, handler(old_apps), handler(new_apps));
            }
        }
        named_details_->set_entries(std::move(details));
        named_add_->set_text(tr(collision ? "Keep both" : "Include"));
        named_add_->set_enabled(available && !remove);
        named_replace_->set_text(tr(remove ? "Delete" : "Replace"));
        named_replace_->set_enabled(available && collision);
    }
    void show_named_import(int index) {
        std::vector<ListEntry> rows;
        if (named_import_) for (const auto &row : named_import_->rows) {
            const auto &local = named_import_->base.profiles;
            auto action = row.missing ? "Unavailable" : !row.include ? "Excluded" : row.remove ? "Delete" :
                row.target != row.name ? "Keep both" : local.count(row.name) ? "Replace" : "Included";
            auto info = row.remove ? "Absent from restore point" : !local.count(row.name) ? "New profile" :
                local.at(row.name) == backup_named_->at(row.name) ? "Identical profile" : "Same name";
            rows.push_back({tr(action) + " · " + row.name, row.target == row.name ? tr(info) : "→ " + row.target, {}});
        }
        if (rows.empty()) rows.push_back({tr(backup_named_ && !named_import_ ? Named::changed : "No session presets in backup."), {}, {}});
        named_rows_->set_entries(std::move(rows));
        named_rows_->set_selected(index, false);
        select_named_import(index);
    }
    void refresh_named_import() {
        named_import_.reset();
        if (backup_named_ && preset_file_.matches(preset_file_.base) &&
            !named_import_.emplace().preview(*backup_named_, history_local_.has_value())) named_import_.reset();
        show_named_import(0);
    }
    void mark_named(bool include, bool replace) {
        size_t i = named_rows_->selected();
        if (!named_import_ || i >= named_import_->rows.size()) return;
        if (auto error = named_import_->mark(i, include, replace, named_target_->text(), *backup_named_))
            return set_status(tr(error), true);
        show_named_import(i);
    }
    void apply_named_import(bool confirmed) {
        if (saving_ || recovering() || pending_mode_ || !portable_ || !named_import_ || !backup_named_ ||
            !preset_file_.matches(preset_file_.base) || !named_import_->base.matches()) return set_status(tr(Named::changed), true);
        auto &base = named_import_->base;
        if (!confirmed) {
            size_t add = 0, replace = 0, remove = 0;
            for (const auto &row : named_import_->rows) if (row.include) {
                if (row.remove) ++remove;
                else if (base.files.count(row.target)) ++replace;
                else ++add;
            }
            if (!add && !replace && !remove) return set_status(tr("Select session presets first."), true);
            return mode_dialog_->present(tr("Restore session presets"), tr("Save") + ": " + std::to_string(add) +
                " · " + tr("Replace") + ": " + std::to_string(replace) + " · " + tr("Delete") + ": " + std::to_string(remove) +
                "\n" + tr("Active settings stay unchanged."), tr("Apply"), [this] { apply_named_import(true); });
        }
        auto checkpoint = [&] {
            SettingsPresets::Draft prior{saved_region_, displayed_app_, saved_terminal_}, checked;
            SettingsHistory::Local local;
            local.shell = prior.term.shell;
            if (!SettingsTransfer::artwork(prior.look.wallpaper)) local.wallpaper = prior.look.wallpaper;
            // Even an empty library is a real undo point for the first import.
            auto bytes = SettingsTransfer::encode(prior, {}, {}, {}, {}, {}, false, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, base.profiles);
            SettingsHistory::Store history;
            bool ready = !SettingsTransfer::decode(bytes, prior, checked) && base.matches() &&
                history.stage(local, bytes, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &preset_file_) &&
                history.ready() && preset_file_.matches(preset_file_.base) && base.matches();
            return history.finish(ready) && ready;
        };
        auto error = named_import_->apply(preset_file_, *backup_named_, checkpoint);
        reset_named_export(false);
        reload_presets({}, true);
        refresh_history();
        refresh_named_import();
        set_status(tr(error ? error : "Presets saved without activation. Use Restore points to undo."), !!error);
    }

    Regions::Snapshot region_export_;
    std::set<std::string> region_marks_;
    std::set<std::string> region_unavailable_;
    Regions::Section backup_regions_;
    std::optional<Regions::Plan> region_import_;
    std::shared_ptr<Switch> export_regions_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> export_region_list_{std::make_shared<ListBox>()};
    std::shared_ptr<ListBox> import_region_list_{std::make_shared<ListBox>()};
    std::shared_ptr<ListBox> import_region_details_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> region_add_, region_overwrite_, region_revert_;
    std::shared_ptr<TextBox> region_target_{std::make_shared<TextBox>()};

    void show_region_export(int index) {
        std::vector<ListEntry> rows;
        for (auto &[name, fields] : region_export_.profiles) {
            std::string text;
            for (auto &field : fields) text += (text.empty() ? "" : " · ") + field;
            auto state = region_unavailable_.count(name) ? "Unavailable" : region_marks_.count(name) ? "Included" : "Excluded";
            rows.push_back({tr(state) + " · " + name, text, {}});
        }
        export_region_list_->set_entries(std::move(rows));
        export_region_list_->set_selected(index, false);
    }
    void reset_region_export(bool enabled) {
        region_marks_.clear();
        region_unavailable_.clear();
        if (enabled && (!region_export_.capture() || region_export_.profiles.empty())) {
            enabled = false;
            set_status(tr("No readable regional profiles."), true);
        }
        if (!enabled) region_export_ = {};
        for (const auto &[name, fields] : region_export_.profiles)
            if (RegionalProfiles::unavailable(fields)) region_unavailable_.insert(name);
        export_regions_->set_checked(enabled, false);
        show_region_export(enabled ? 0 : -1);
    }
    void select_region_import(size_t index) {
        std::vector<ListEntry> details;
        bool valid = region_import_ && index < region_import_->rows.size();
        bool collision = false, remove = false, available = false;
        region_target_->clear();
        if (valid) {
            auto &row = region_import_->rows[index];
            auto &existing = region_import_->base.profiles;
            collision = existing.count(row.name);
            remove = row.remove;
            available = !row.missing;
            if (available && !remove && row.target != row.name) region_target_->set_text(row.target);
            auto labels = current_preset().fields();
            for (int i = 0; i < RegionalProfiles::count; ++i) {
                auto before = collision ? existing.at(row.name)[i] : "—";
                auto after = remove ? "—" : backup_regions_->at(row.name)[i];
                auto label = tr(labels[i].label);
                if (row.missing & (1u << i)) label += " · " + tr("Unavailable");
                details.push_back({label, before + " → " + after, {}});
            }
        }
        import_region_details_->set_entries(std::move(details));
        region_add_->set_text(tr(collision ? "Keep both" : "Include"));
        region_add_->set_enabled(available && !remove);
        region_overwrite_->set_text(tr(remove ? "Delete" : "Replace"));
        region_overwrite_->set_enabled(available && collision);
    }
    void show_region_import(int index) {
        std::vector<ListEntry> rows;
        if (region_import_) for (auto &row : region_import_->rows) {
            auto &existing = region_import_->base.profiles;
            bool collision = existing.count(row.name);
            auto label = row.missing ? "Unavailable" : !row.include ? "Excluded" : row.remove ? "Delete" : row.name != row.target ? "Keep both" :
                         collision ? "Replace" : "Included";
            auto info = row.remove ? "Absent from restore point" : !collision ? "New profile" :
                existing.at(row.name) == backup_regions_->at(row.name) ? "Identical profile" : "Same name";
            rows.push_back({tr(label) + " · " + row.name, row.name == row.target ? tr(info) : "→ " + row.target, {}});
        }
        if (rows.empty()) rows.push_back({tr(!backup_regions_ ? "No regional profiles in backup." :
            region_import_ ? "No regional profiles." : Regions::changed), {}, {}});
        import_region_list_->set_entries(std::move(rows));
        import_region_list_->set_selected(index, false);
        select_region_import(index);
    }
    void refresh_region_import() {
        region_import_.reset();
        if (backup_regions_ && preset_file_.matches(preset_file_.base) &&
            !region_import_.emplace().preview(*backup_regions_, history_local_.has_value())) region_import_.reset();
        region_revert_->set_enabled(region_import_ && history_local_);
        show_region_import(0);
    }
    void select_region_checkpoint() {
        if (!history_local_ || !region_import_ || !backup_regions_) return;
        auto &existing = region_import_->base.profiles;
        for (const auto &row : region_import_->rows)
            if (row.missing && (!existing.count(row.name) || existing.at(row.name) != backup_regions_->at(row.name)))
                return set_status(tr("Some profiles are unavailable. Select profiles individually."), true);
        for (auto &row : region_import_->rows) {
            row.target = row.name;
            row.include = row.remove || !existing.count(row.name) || existing.at(row.name) != backup_regions_->at(row.name);
        }
        show_region_import(0);
        set_status(tr("Review replacements and deletions before restoring the library."));
    }
    void mark_region(bool include, bool replace) {
        size_t i = import_region_list_->selected();
        if (!region_import_ || i >= region_import_->rows.size()) return;
        if (auto error = region_import_->mark(i, include, replace, region_target_->text(), *backup_regions_))
            return set_status(tr(error), true);
        show_region_import(i);
    }
    void apply_region_import(bool confirmed) {
        if (saving_ || recovering() || pending_mode_ || !portable_ || !region_import_ || !backup_regions_ ||
            !preset_file_.matches(preset_file_.base) || !region_import_->base.matches())
            return set_status(tr(Regions::changed), true);
        if (!confirmed) {
            size_t save = 0, remove = 0;
            for (auto &row : region_import_->rows) if (row.include) row.remove ? ++remove : ++save;
            if (!save && !remove) return set_status(tr("Select regional profiles first."), true);
            return mode_dialog_->present(tr("Restore regional profiles"), tr("Save") + ": " + std::to_string(save) +
                " · " + tr("Delete") + ": " + std::to_string(remove) + "\n" + tr("Active settings stay unchanged."),
                tr("Apply"), [this] { apply_region_import(true); });
        }
        auto checkpoint = [&] {
            SettingsPresets::Draft prior{saved_region_, displayed_app_, saved_terminal_};
            SettingsHistory::Local local;
            local.shell = prior.term.shell;
            if (!SettingsTransfer::artwork(prior.look.wallpaper)) local.wallpaper = prior.look.wallpaper;
            auto &base = region_import_->base;
            auto bytes = SettingsTransfer::regional_checkpoint(prior, base.profiles);
            SettingsHistory::Store history;
            bool ready = !bytes.empty() &&
                history.stage(local, bytes, nullptr, nullptr, nullptr, nullptr, nullptr, &base, &preset_file_) &&
                history.ready() && preset_file_.matches(preset_file_.base) && base.matches();
            return history.finish(ready) && ready;
        };
        auto error = region_import_->apply(preset_file_, *backup_regions_, checkpoint);
        if (!error) {
            reset_region_export(false);
            for (const auto &row : region_import_->rows) if (row.include && !row.remove) {
                region_name_ = row.target;
                break;
            }
        }
        refresh_history();
        refresh_region_import();
        set_status(tr(error ? error : "Profiles saved. Use Restore points to undo or Regional profiles to activate."), !!error);
    }

    Sets::Snapshot set_export_;
    std::set<std::string> set_marks_;
    Sets::Section backup_sets_;
    std::optional<Sets::Plan> set_plan_;
    std::shared_ptr<Switch> export_sets_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Switch> restore_sets_{std::make_shared<Switch>("", false)};
    std::shared_ptr<ListBox> export_set_list_{std::make_shared<ListBox>()}, import_sets_{std::make_shared<ListBox>()};
    std::shared_ptr<ListBox> set_docs_{std::make_shared<ListBox>()};
    std::shared_ptr<TextBox> set_from_{std::make_shared<TextBox>()}, set_to_{std::make_shared<TextBox>()};
    std::shared_ptr<TextBox> set_name_{std::make_shared<TextBox>()};

    void show_set_export(int index) {
        std::vector<ListEntry> rows;
        for (const auto &[name, docs] : set_export_.profile.sets)
            rows.push_back({tr(set_marks_.count(name) ? "Included" : "Excluded") + " · " + name, std::to_string(docs.size()), {}});
        export_set_list_->set_entries(std::move(rows));
        export_set_list_->set_selected(index, false);
    }
    void reset_set_export(bool enabled) {
        set_export_ = {};
        set_marks_.clear();
        if (enabled && (!set_export_.capture() || set_export_.profile.sets.empty())) {
            set_export_ = {};
            enabled = false;
            set_status(tr("No readable document sets."), true);
        }
        export_sets_->set_checked(enabled, false);
        show_set_export(enabled ? 0 : -1);
    }
    void select_set(size_t i) {
        std::vector<ListEntry> docs;
        set_name_->clear();
        if (set_plan_ && i < set_plan_->rows.size()) {
            auto &row = set_plan_->rows[i];
            set_name_->set_text(row.target);
            const auto &originals = backup_sets_->sets.at(row.name);
            for (size_t j = 0; j < row.docs.size(); ++j) {
                auto &path = row.docs[j].path;
                auto label = row.unavailable.count(path) ? tr("Unavailable") + " · " : "✓ ";
                append_text(docs, label + (path == originals[j].path ? path : originals[j].path + " → " + path));
            }
            auto local = set_plan_->base.profile.sets.find(row.target);
            if (local != set_plan_->base.profile.sets.end()) {
                append_text(docs, tr("Same name") + " · " + row.target);
                for (auto &doc : local->second) append_text(docs, "− " + doc.path);
            }
        }
        if (set_plan_ && set_plan_->full) {
            for (auto &[name, files] : set_plan_->base.profile.sets)
                if (!backup_sets_->sets.count(name)) append_text(docs, tr("Delete") + " · " + name);
        }
        set_docs_->set_entries(std::move(docs));
    }
    void show_sets(int index = 0) {
        std::vector<ListEntry> rows;
        if (set_plan_) for (const auto &row : set_plan_->rows) {
            bool same = set_plan_->base.profile.sets.count(row.target);
            auto action = !row.include && !set_plan_->full ? "Excluded" : same ? "Replace" : "Included";
            rows.push_back({tr(action) + " · " + row.name + (row.target == row.name ? "" : " → " + row.target),
                (same ? tr("Same name") + " · " : "") + std::to_string(row.docs.size()) + " · " + tr("Unavailable") +
                ": " + std::to_string(row.unavailable.size()), {}});
        }
        if (rows.empty()) rows.push_back({tr(!backup_sets_ ? "No document sets in backup." : set_plan_ ?
            "Empty document catalog" : "Check folders and refresh the preview."), {}, {}});
        import_sets_->set_entries(std::move(rows));
        import_sets_->set_selected(index, false);
        select_set(index);
        restore_sets_->set_enabled(set_plan_ && history_local_.has_value());
        restore_sets_->set_checked(set_plan_ && set_plan_->full, false);
    }
    void refresh_sets(bool full = false) {
        set_plan_.reset();
        if (backup_sets_ && preset_file_.matches(preset_file_.base) &&
            set_plan_.emplace().preview(*backup_sets_, set_from_->text(), set_to_->text())) {
            set_plan_->full = full && history_local_.has_value();
        } else set_plan_.reset();
        show_sets();
    }
    void reset_sets(Sets::Section data) {
        backup_sets_ = std::move(data);
        set_from_->clear();
        set_to_->clear();
        refresh_sets();
    }
    void choose_set(bool include, bool replace) {
        size_t i = import_sets_->selected();
        if (!set_plan_ || set_plan_->full || i >= set_plan_->rows.size()) return;
        auto &row = set_plan_->rows[i];
        auto name = include ? set_name_->text() : row.name;
        if (!Sets::Profile::valid_text(name, 64) || ProfileIO::trim(name) != name) return set_status(tr(Sets::invalid), true);
        if (include && !replace && set_plan_->base.profile.sets.count(name))
            return set_status(tr("Same name. Rename or choose Replace."), true);
        for (const auto &other : set_plan_->rows)
            if (include && &other != &row && other.include && other.target == name)
                return set_status(tr("Choose a distinct name for each selected set."), true);
        row.target = name;
        row.include = include;
        row.replace = replace;
        show_sets(i);
    }
    void apply_sets(bool confirmed) {
        if (saving_ || !backup_sets_ || !set_plan_) return set_status(tr("Check folders and refresh the preview."), true);
        if (!preset_file_.matches(preset_file_.base)) return set_status(tr(backup_changed), true);
        if (!set_plan_->current()) {
            refresh_sets();
            return set_status(tr(Sets::changed), true);
        }
        if (!confirmed) {
            size_t count = 0, missing = 0;
            for (auto &row : set_plan_->rows) if (row.include || set_plan_->full) {
                ++count;
                missing += row.unavailable.size();
            }
            if (!count && !set_plan_->full) return set_status(tr("Select document sets first."), true);
            return mode_dialog_->present(tr("Apply document sets"), tr(set_plan_->full ? "Replace the entire document catalog?" :
                "Save selected document sets?") + " " + std::to_string(count) + " · " + tr("Unavailable") + ": " +
                std::to_string(missing), tr("Apply"), [this] { apply_sets(true); });
        }
        auto checkpoint = [&] {
            SettingsPresets::Draft prior{saved_region_, displayed_app_, saved_terminal_}, checked;
            SettingsHistory::Local local;
            local.shell = prior.term.shell;
            if (!SettingsTransfer::artwork(prior.look.wallpaper)) local.wallpaper = prior.look.wallpaper;
            auto &base = set_plan_->base;
            auto bytes = SettingsTransfer::encode(prior, {}, {}, {}, {}, {}, false, {}, {}, {}, {}, {}, {}, {}, {}, {}, base.profile);
            SettingsHistory::Store history;
            bool ready = !SettingsTransfer::decode(bytes, prior, checked) &&
                history.stage(local, bytes, nullptr, nullptr, nullptr, nullptr, &base) && history.ready() &&
                preset_file_.matches(preset_file_.base) && base.matches();
            return history.finish(ready) && ready;
        };
        auto error = set_plan_->apply(preset_file_, checkpoint);
        if (!error) reset_set_export(false);
        refresh_history();
        refresh_sets();
        set_status(tr(error ? error : "Document sets saved."), !!error);
    }

    void build_presets_tab() {
        presets_tab_ = int(pages_.size());
        auto page = std::make_shared<TabPage>("SessionPresets");
        auto history = std::make_shared<SectionCard>("Restore points", "Five automatic points and eight named configurations. Preview to choose sections.");
        history->add_row("Configuration name", "1–64 bytes", configuration_name_);
        save_configuration_ = button("Save configuration");
        rename_configuration_ = button("Rename");
        save_configuration_->on_click.connect([this] { save_configuration(false); });
        rename_configuration_->on_click.connect([this] { save_configuration(true); });
        history->add_full_widget(dir_actions({save_configuration_, rename_configuration_}), 38);
        history->add_row("Show named configurations", "Only saved settings are captured. Drafts are excluded.", named_history_);
        named_history_->on_toggled.connect([this](bool) { refresh_history(); });
        history->add_full_widget(history_list_, 144);
        auto preview = button("Preview point"), remove = button("Delete"), reload = button("Refresh");
        preview->on_click.connect([this] { history_action(false); });
        remove->on_click.connect([this] { history_action(true); });
        reload->on_click.connect([this] { refresh_history(); });
        auto export_point = button("Export point");
        export_point->on_click.connect([this] { prepare_point_export(); });
        history_list_->on_selected.connect([this](int) {
            point_export_.reset();
            show_point_parts(-1);
        });
        history->add_full_widget(dir_actions({preview, export_point, remove, reload}), 38);
        history->add_full_widget(point_parts_, 156);
        point_parts_->on_selected.connect([this](int i) { select_point_part(i); });
        point_include_->on_toggled.connect([this](bool checked) {
            int i = point_parts_->selected();
            if (point_export_ && point_export_->preset_row(i)) {
                auto &name = point_export_->preset_names[i - PointExport::Count];
                if (checked) point_export_->selected_presets.insert(name);
                else point_export_->selected_presets.erase(name);
                return show_point_parts(i);
            }
            if (!point_export_ || i < 0 || i >= PointExport::Count || !point_export_->available[i]) return;
            point_export_->selected[i] = checked;
            if (i == PointExport::Positions && checked) point_export_->selected[PointExport::LauncherPins] = true;
            if (i == PointExport::LauncherPins && !checked) point_export_->selected[PointExport::Positions] = false;
            show_point_parts(i);
        });
        history->add_row("Include selected section", "Always included: region, input, appearance, desktop and terminal", point_include_);
        save_point_ = button("Save backup");
        save_point_->set_enabled(false);
        point_include_->set_enabled(false);
        save_point_->on_click.connect([this] { if (point_export_) pick_backup(true, point_export_); });
        history->add_full_widget(save_point_, 38);
        page->add_card(history);
        auto backup = std::make_shared<SectionCard>("Settings backup", "Always included: region, input, appearance, desktop and terminal");
        backup->add_row("Export document associations", "Desktop IDs and inheritance only", export_mime_);
        backup->add_row("Export startup apps", "Application IDs and login preferences only", export_startup_);
        backup->add_row("Export shell preference", "Only sh and zsh identifiers", export_shell_);
        backup->add_row("Export SzpontEdit defaults", "Preferences only; no documents, history or drafts", export_editor_);
        backup->add_row("Export SzpontView defaults", "Zoom and slideshow only; no image history", export_viewer_);
        backup->add_row("Export workspaces", "Names and startup workspace", export_workspaces_);
        backup->add_row("Export keyboard shortcuts", "Key combinations and desktop IDs only", export_keys_);
        backup->add_row("Export regional profiles", "Selected names and all six regional settings", export_regions_);
        export_regions_->on_toggled.connect([this](bool enabled) { reset_region_export(enabled); });
        backup->add_full_widget(export_region_list_, 132);
        auto mark_profile = button("Include / exclude profile");
        mark_profile->on_click.connect([this] {
            size_t i = export_region_list_->selected();
            if (i >= region_export_.profiles.size()) return;
            auto &name = std::next(region_export_.profiles.begin(), i)->first;
            if (region_unavailable_.count(name)) return set_status(tr("Invalid or unavailable"), true);
            if (!region_marks_.erase(name)) region_marks_.insert(name);
            show_region_export(i);
        });
        backup->add_full_widget(mark_profile, 38);
        backup->add_row("Export session presets", "Selected presets include wallpaper and shell paths, display IDs and MIME choices.", export_named_);
        export_named_->on_toggled.connect([this](bool enabled) { reset_named_export(enabled); });
        backup->add_full_widget(named_exports_, 132);
        auto mark_preset = button("Include / exclude preset");
        mark_preset->on_click.connect([this] {
            size_t i = named_exports_->selected();
            if (i >= named_export_.profiles.size()) return;
            const auto &name = std::next(named_export_.profiles.begin(), i)->first;
            if (!named_marks_.erase(name)) named_marks_.insert(name);
            show_named_export(i);
        });
        backup->add_full_widget(mark_preset, 38);
        backup->add_row("Export pinned documents and folders", "Labels, paths and metadata only. No file contents.", export_documents_);
        export_documents_->on_toggled.connect([this](bool enabled) { reset_document_export(enabled); });
        backup->add_full_widget(document_exports_, 132);
        auto mark_document = button("Include / exclude pin");
        mark_document->on_click.connect([this] {
            size_t i = document_exports_->selected();
            if (i >= document_marks_.size()) return;
            document_marks_[i] = !document_marks_[i];
            show_document_export(i);
        });
        backup->add_full_widget(mark_document, 38);
        backup->add_row("Include pin positions", "Line, column and encoding only", export_positions_);
        export_positions_->on_toggled.connect([this](bool) { show_document_export(document_exports_->selected()); });
        auto position = button("Next position from document sets");
        position->on_click.connect([this] { choose_pin_position(); });
        backup->add_full_widget(position, 38);
        backup->add_full_widget(calc_exports_, 150);
        auto mark_format = button("Include / exclude SzpontCalc profile"), reload_format = button("Refresh");
        mark_format->on_click.connect([this] {
            size_t i = calc_exports_->selected();
            if (i >= Calc::Native::Count) return;
            if (!calc_export_.matches()) return set_status(tr(Calc::changed), true);
            if (!calc_export_.values[i]) return set_status(tr("Choose a format in SzpontCalc first."), true);
            calc_marks_ ^= 1ULL << i;
            show_calc_export(i, false);
        });
        reload_format->on_click.connect([this] { show_calc_export(0, true); });
        backup->add_full_widget(dir_actions({mark_format, reload_format}), 38);
        show_calc_export(0, true);
        backup->add_row("Export document sets", "Selected names and paths are saved unencrypted.", export_sets_);
        export_sets_->on_toggled.connect([this](bool enabled) { reset_set_export(enabled); });
        backup->add_full_widget(export_set_list_, 132);
        auto mark_set = button("Include / exclude set");
        mark_set->on_click.connect([this] {
            size_t i = export_set_list_->selected();
            const auto &sets = set_export_.profile.sets;
            if (i >= sets.size()) return;
            auto &name = std::next(sets.begin(), i)->first;
            if (!set_marks_.erase(name)) set_marks_.insert(name);
            show_set_export(i);
        });
        backup->add_full_widget(mark_set, 38);
        backup->add_row("Export workspace rules", "Select individual rules on Desktop. No window geometry.", export_rules_);
        backup->add_row("Export display mode", "All active outputs and refresh rates", export_screen_);
        backup->add_row("Export user folders", "Only locations relative to HOME", export_dirs_);
        backup->add_row("Export directory bookmarks", "HOME and XDG are portable; other paths stay absolute", export_bookmarks_);
        backup->add_row("Export custom wallpaper", "Include the original PNG or JPEG (up to 32 MiB)", export_wallpaper_);
        backup->add_row("Default launcher scope", "Export the saved search scope", export_scope_);
        backup->add_row(Searches::titles[Searches::Terminal], "All definitions, unencrypted. No results or history.", catalogs_[Searches::Terminal].include);
        auto &file_toggle = catalogs_[Searches::Files].include;
        backup->add_row(Searches::titles[Searches::Files], "Selected queries are saved unencrypted.", file_toggle);
        file_toggle->on_toggled.connect([this](bool enabled) { reset_file_export(enabled); });
        file_export_list_->on_selected.connect([this](int i) { select_file_export(i); });
        backup->add_full_widget(file_export_list_, 132);
        backup->add_full_widget(file_export_details_, 96);
        auto mark_file = button("Include / exclude search");
        mark_file->on_click.connect([this] {
            size_t index = file_export_list_->selected();
            const auto &files = file_export_.reviewed.files;
            if (index >= files.size()) return;
            const auto &name = std::next(files.begin(), index)->first;
            if (!file_export_.selected.erase(name)) file_export_.selected.insert(name);
            show_file_export(index);
        });
        backup->add_full_widget(mark_file, 38);
        backup->add_row("Desktop searches", "Selected queries are saved unencrypted.", export_queries_toggle_);
        export_queries_toggle_->on_toggled.connect([this](bool enabled) { reset_query_export(enabled); });
        backup->add_full_widget(export_queries_list_, 132);
        auto mark_query = button("Include / exclude search");
        mark_query->on_click.connect([this] {
            size_t i = export_queries_list_->selected();
            if (i >= query_marks_.size()) return;
            query_marks_[i] = !query_marks_[i];
            show_query_export(i);
        });
        backup->add_full_widget(mark_query, 38);
        backup->add_row("Export pinned snippets", "Selected text is saved unencrypted. History is excluded.", export_text_);
        backup->add_full_widget(export_list_, 132);
        backup->add_full_widget(export_text_view_, 116);
        backup->add_row("Include this text", "Select each snippet separately", mark_text_);
        export_text_->on_toggled.connect([this](bool enabled) { reset_export_text(enabled); });
        export_list_->on_selected.connect([this](int i) { sync_export_text(i); });
        mark_text_->on_toggled.connect([this](bool checked) {
            int i = export_list_->selected();
            if (size_t(i) >= export_marks_.size()) return;
            export_marks_[i] = checked;
            show_export_text(i);
        });
        reset_export_text(false);
        export_backup_ = button("Export backup");
        auto open = button("Import backup");
        cancel_import_ = button("Close preview");
        cancel_import_->set_enabled(false);
        export_backup_->on_click.connect([this] { pick_backup(true); });
        open->on_click.connect([this] { pick_backup(false); });
        cancel_import_->on_click.connect([this] { set_status({}); reload_presets({}); });
        backup->add_full_widget(dir_actions({export_backup_, open, cancel_import_}), 38);
        backup_state_ = std::make_shared<Label>();
        backup_path_ = std::make_shared<Label>();
        backup->add_full_widget(backup_state_, 24);
        backup->add_full_widget(backup_path_, 24);
        finish_backup_ = button("Finish export");
        discard_backup_ = button("Discard export");
        auto refresh = button("Refresh");
        finish_backup_->on_click.connect([this] { resolve_backup(false); });
        discard_backup_->on_click.connect([this] { resolve_backup(true); });
        refresh->on_click.connect([this] { refresh_backup(); set_status({}); });
        backup->add_full_widget(dir_actions({finish_backup_, discard_backup_, refresh}), 38);
        page->add_card(backup);
        auto documents = std::make_shared<SectionCard>("Restore launcher pins", "Approve local targets individually. Home paths follow this account.");
        documents->add_full_widget(document_rows_, 174);
        auto toggle_document = button("Include / exclude pin"), reload_documents = button("Refresh"), save_documents = button("Restore launcher pins");
        toggle_document->on_click.connect([this] {
            size_t i = document_rows_->selected();
            if (!document_import_ || i >= document_import_->rows.size()) return;
            auto &row = document_import_->rows[i];
            if (!row.target) return set_status(tr(row.status), true);
            row.include = !row.include;
            show_document_import(i);
            show_comparison();
        });
        reload_documents->on_click.connect([this] { refresh_document_import(); show_comparison(); });
        save_documents->on_click.connect([this] { apply_document_import(false); });
        documents->add_full_widget(dir_actions({toggle_document, reload_documents}), 38);
        auto choose_position = button("Use backup position / keep local");
        choose_position->on_click.connect([this] {
            size_t i = document_rows_->selected();
            if (!document_import_ || i >= document_import_->rows.size()) return;
            auto &row = document_import_->rows[i];
            if (!row.target || !(*backup_documents_)[i].has_positions || row.target->folder) return;
            row.use_position = !row.use_position;
            show_document_import(i);
        });
        auto choose_label = button("Use backup label / keep local");
        choose_label->on_click.connect([this] {
            size_t i = document_rows_->selected();
            if (!document_import_ || i >= document_import_->rows.size()) return;
            auto &row = document_import_->rows[i];
            if (!row.target || !row.previous || row.previous->label == row.target->label) return;
            row.keep_label = !row.keep_label;
            show_document_import(i);
        });
        documents->add_full_widget(dir_actions({choose_position, choose_label}), 38);
        documents->add_row("Replace", "Off: merge accepted pins first. On: remove all other pins.", replace_documents_);
        replace_documents_->on_toggled.connect([this](bool) { show_document_import(document_rows_->selected()); });
        documents->add_full_widget(document_result_, 132);
        documents->add_full_widget(save_documents, 38);
        page->add_card(documents);
        refresh_document_import();
        auto formats = std::make_shared<SectionCard>("SzpontCalc exchange profiles", "Choose each format separately. Excluded profiles stay local.");
        formats->add_full_widget(calc_rows_, 164);
        auto toggle_format = button("Use backup / keep local"), refresh_formats = button("Refresh"), save_formats = button("Restore selected profiles");
        toggle_format->on_click.connect([this] {
            size_t i = calc_rows_->selected();
            if (!calc_import_ || i >= Calc::Native::Count || !backup_calc_.contains(i) ||
                backup_calc_.values[i] == calc_import_->values[i]) return;
            calc_accept_ ^= 1ULL << i;
            show_calc_import(i);
            show_comparison();
        });
        refresh_formats->on_click.connect([this] { refresh_calc_import(); show_comparison(); });
        save_formats->on_click.connect([this] { apply_calc_import(); });
        formats->add_full_widget(dir_actions({toggle_format, refresh_formats}), 38);
        formats->add_full_widget(save_formats, 38);
        page->add_card(formats);
        refresh_calc_import();
        auto named = std::make_shared<SectionCard>("Restore session presets", "Account → backup. Active settings stay unchanged.");
        named->add_full_widget(named_rows_, 156);
        named_rows_->on_selected.connect([this](int i) { select_named_import(i); });
        named->add_full_widget(named_details_, 204);
        named->add_row("Import as", "Include or Keep both: leave blank for automatic naming", named_target_);
        auto skip_named = button("Skip"), save_named = button("Restore session presets"), reload_named = button("Refresh");
        named_add_->on_click.connect([this] { mark_named(true, false); });
        named_replace_->on_click.connect([this] { mark_named(true, true); });
        skip_named->on_click.connect([this] { mark_named(false, false); });
        reload_named->on_click.connect([this] { refresh_named_import(); });
        save_named->on_click.connect([this] { apply_named_import(false); });
        named->add_full_widget(dir_actions({named_add_, named_replace_, skip_named}), 38);
        named->add_full_widget(dir_actions({reload_named, save_named}), 38);
        page->add_card(named);
        refresh_named_import();
        auto regional = std::make_shared<SectionCard>("Restore regional profiles", "Account → backup. Active settings stay unchanged.");
        regional->add_full_widget(import_region_list_, 156);
        import_region_list_->on_selected.connect([this](int i) { select_region_import(i); });
        regional->add_full_widget(import_region_details_, 204);
        regional->add_row("Import as", "Include or Keep both: leave blank for automatic naming", region_target_);
        region_add_ = button("Include");
        region_overwrite_ = button("Replace");
        auto skip_region = button("Skip"), save_regions = button("Restore regional profiles"), reload_regions = button("Refresh");
        region_add_->on_click.connect([this] { mark_region(true, false); });
        region_overwrite_->on_click.connect([this] { mark_region(true, true); });
        skip_region->on_click.connect([this] { mark_region(false, false); });
        reload_regions->on_click.connect([this] { refresh_region_import(); });
        save_regions->on_click.connect([this] { apply_region_import(false); });
        regional->add_full_widget(dir_actions({region_add_, region_overwrite_, skip_region}), 38);
        region_revert_ = button("Select all library changes from restore point");
        region_revert_->on_click.connect([this] { select_region_checkpoint(); });
        regional->add_full_widget(region_revert_, 38);
        regional->add_full_widget(dir_actions({reload_regions, save_regions}), 38);
        auto review_region = button("Review saved profiles for activation");
        review_region->on_click.connect([this] { select_tab(region_tab_); });
        regional->add_full_widget(review_region, 38);
        page->add_card(regional);
        refresh_region_import();
        auto sets = std::make_shared<SectionCard>("FilePicker document sets", "Unavailable paths are kept for repair without approval. Apply sets separately.");
        sets->add_row("Original folder", "Optional absolute prefix", set_from_);
        sets->add_row("New folder", "Refresh after changing folders", set_to_);
        for (auto box : {set_from_, set_to_}) box->on_text_changed.connect([this](const std::string &) {
            set_plan_.reset();
            show_sets();
        });
        auto rescan = button("Refresh");
        rescan->on_click.connect([this] { refresh_sets(); });
        sets->add_full_widget(rescan, 38);
        sets->add_full_widget(import_sets_, 156);
        import_sets_->on_selected.connect([this](int i) { select_set(i); });
        sets->add_full_widget(set_docs_, 160);
        sets->add_row("Destination name", "Rename to keep both sets", set_name_);
        auto add_set = button("Include"), replace_set = button("Replace"), skip_set = button("Exclude");
        add_set->on_click.connect([this] { choose_set(true, false); });
        replace_set->on_click.connect([this] { choose_set(true, true); });
        skip_set->on_click.connect([this] { choose_set(false, false); });
        sets->add_full_widget(dir_actions({add_set, replace_set, skip_set}), 38);
        sets->add_row("Restore entire catalog", "Local points only. Removes sets absent from the point.", restore_sets_);
        restore_sets_->on_toggled.connect([this](bool enabled) { refresh_sets(enabled); });
        auto apply_sets_button = button("Apply document sets");
        apply_sets_button->on_click.connect([this] { apply_sets(false); });
        sets->add_full_widget(apply_sets_button, 38);
        page->add_card(sets);
        auto keys = std::make_shared<SectionCard>("Keyboard shortcuts", "Current → preset or backup. Apply shortcuts separately through the desktop.");
        keys->add_dynamic_row([this] {
            return std::make_pair(tr("Preset name"), !portable_ && !recovery_other_ && backup_keys_ ? selected_preset() : "—");
        });
        keys->add_full_widget(import_state_, 26);
        review_before_ = button("Review previous");
        review_proposed_ = button("Review proposed");
        forget_import_ = button("Discard record");
        review_before_->on_click.connect([this] { review_import(true); });
        review_proposed_->on_click.connect([this] { review_import(false); });
        forget_import_->on_click.connect([this] {
            mode_dialog_->present(tr("Discard record"), tr("Delete recovery data and keep current shortcuts?"),
                                  tr("Discard"), [this] { discard_key_import(); });
        });
        keys->add_full_widget(dir_actions({review_before_, review_proposed_, forget_import_}), 38);
        keys->add_full_widget(key_compare_, 210);
        keys->add_row("Include selected shortcut", "Select both actions to swap their keys", include_key_);
        key_compare_->on_selected.connect([this](int row) { select_key_import(row); });
        include_key_->on_toggled.connect([this](bool enabled) {
            int row = key_compare_->selected();
            if (!keys_readable_ || row < 0 || size_t(row) >= key_marks_.size()) return;
            key_marks_[row] = enabled;
            show_key_preview();
        });
        restore_keys_ = button("Apply selected shortcuts");
        select_all_keys_ = button("Select all shortcut changes");
        select_all_keys_->on_click.connect([this] {
            if (!keys_readable_ || shortcut_timer_) return;
            for (size_t i = 0; i < key_marks_.size(); ++i) key_marks_[i] = changed_key(i);
            show_key_preview();
        });
        keys->add_full_widget(select_all_keys_, 38);
        restore_keys_->on_click.connect([this] { import_keys(); });
        keys->add_full_widget(restore_keys_, 38);
        page->add_card(keys);
        auto queries = std::make_shared<SectionCard>("Desktop searches", "Choose searches and folders. Restart the desktop after applying.");
        queries->add_full_widget(queries_list_, 166);
        queries_list_->on_selected.connect([this](int i) { select_query(i); });
        auto query_button = [this](const char *label, QueryAction action) {
            auto control = button(label);
            control->on_click.connect([this, action] { change_query(action); });
            return control;
        };
        queries->add_full_widget(dir_actions({query_button("Append", QueryAction::Include),
            query_button("Replace", QueryAction::Replace), query_button("Skip", QueryAction::Skip)}), 38);
        queries->add_full_widget(query_name_, 36);
        queries->add_full_widget(query_button("Rename and append", QueryAction::Rename), 38);
        queries->add_full_widget(query_paths_, 116);
        auto reload_queries = button("Refresh");
        reload_queries->on_click.connect([this] { read_queries(std::move(backup_queries_)); });
        queries->add_full_widget(dir_actions({query_button("Choose folder", QueryAction::Map), reload_queries}), 38);
        import_scope_->set_enabled(false);
        restore_catalog_->set_enabled(false);
        queries->add_row("Default launcher scope", "Use the scope from the backup", import_scope_);
        queries->add_row("Restore entire catalog", "Restore point only. Replaces all local searches, ignoring selection.", restore_catalog_);
        auto stage_searches = button("Stage desktop searches only");
        stage_searches->on_click.connect([this] { stage_queries(); });
        queries->add_full_widget(stage_searches, 38);
        page->add_card(queries);
        for (auto app : Searches::apps) {
            auto &p = catalogs_[app];
            auto card = std::make_shared<SectionCard>(Searches::titles[app], "Skipped searches keep local definitions. Restart the app after applying.");
            card->add_full_widget(p.list, 156);
            p.list->on_selected.connect([this, app](int i) { select_catalog_row(app, i); });
            card->add_full_widget(p.details, 124);
            auto action = [this, app](const char *label, QueryAction choice) {
                auto b = button(label);
                b->on_click.connect([this, app, choice] { change_catalog(app, choice); });
                return b;
            };
            card->add_full_widget(dir_actions({action("Append", QueryAction::Include), action("Replace", QueryAction::Replace),
                                               action("Skip", QueryAction::Skip)}), 38);
            card->add_full_widget(p.name, 36);
            card->add_full_widget(action("Rename and append", QueryAction::Rename), 38);
            if (app == Searches::Files) {
                card->add_row("Choose folder", "HOME folders are matched automatically. Reassign missing folders or skip.", nullptr);
                card->add_full_widget(p.folder, 36);
                card->add_full_widget(action("Choose folder", QueryAction::Map), 38);
            }
            p.full->set_enabled(false);
            card->add_row("Restore entire catalog", "Restore point only. Replaces all local searches, ignoring selection.", p.full);
            auto stage = button("Stage searches"), reload = button("Refresh");
            stage->on_click.connect([this, app] { stage_catalog(app); });
            reload->on_click.connect([this, app] { read_catalog(app); });
            card->add_full_widget(dir_actions({stage, reload}), 38);
            page->add_card(card);
        }
        auto snippets = std::make_shared<SectionCard>("Pinned snippets", "Choose backup texts to append or replace. Unselected local pins stay first.");
        snippets->add_full_widget(clip_list_, 148);
        snippets->add_full_widget(clip_text_, 124);
        snippets->add_row("Local matches", "Replace affects only the selected local match", nullptr);
        snippets->add_full_widget(clip_local_, 114);
        snippets->add_full_widget(local_text_, 124);
        clip_list_->on_selected.connect([this](int i) { select_clip(i); });
        clip_local_->on_selected.connect([this](int i) { select_local_clip(i); });
        append_clip_ = button("Append");
        replace_clip_ = button("Replace");
        skip_clip_ = button("Skip");
        append_clip_->on_click.connect([this] { choose_clip(Clips::Plan::append); });
        skip_clip_->on_click.connect([this] { choose_clip(Clips::Plan::skip); });
        replace_clip_->on_click.connect([this] {
            int i = clip_local_->selected();
            if (size_t(i) < clip_matches_.size()) choose_clip(clip_matches_[i]);
        });
        auto refresh_snippets = button("Refresh local pins");
        refresh_snippets->on_click.connect([this] { refresh_clips(); });
        snippets->add_full_widget(dir_actions({append_clip_, replace_clip_, skip_clip_, refresh_snippets}), 38);
        stage_clips_ = button("Stage selected snippets only");
        stage_clips_->on_click.connect([this] { stage_clips(); });
        snippets->add_full_widget(stage_clips_, 38);
        page->add_card(snippets);
        auto files = std::make_shared<SectionCard>("Session presets", "Save the current draft under a new name.");
        files->add_full_widget(preset_list_, 132);
        files->add_row("Preset name", {}, preset_name_);
        save_types_->on_selected.connect([this](int index) { show_preset_apps(index); });
        files->add_full_widget(save_types_, 180);
        files->add_full_widget(preset_apps_, 132);
        auto choose_type = button("Use selected app in preset only");
        choose_type->on_click.connect([this] { edit_save_type(TypeAction::Choose); });
        files->add_full_widget(choose_type, 38);
        auto capture_account = button("Capture all account associations");
        capture_account->on_click.connect([this] {
            std::string type;
            if (auto error = preset_mime_.capture_account(app_drafts_, app_base_, type))
                return set_status(type + ": " + tr(error), true);
            show_save_types(0);
            set_status(tr("Captured pending choices and saved defaults. Review before saving the preset."));
        });
        files->add_full_widget(capture_account, 38);
        auto capture_type = button("Use draft or current app"), inherit_type = button("Restore inheritance"),
             exclude_type = button("Exclude");
        capture_type->on_click.connect([this] { edit_save_type(TypeAction::Capture); });
        inherit_type->on_click.connect([this] { edit_save_type(TypeAction::Inherit); });
        exclude_type->on_click.connect([this] { edit_save_type(TypeAction::Exclude); });
        files->add_full_widget(dir_actions({capture_type, inherit_type, exclude_type}), 38);
        update_types_->on_click.connect([this] {
            mode_dialog_->present(tr("Replace only document associations?"), selected_preset(),
                                  tr("Replace"), [this] { update_preset_types(); });
        });
        files->add_full_widget(update_types_, 38);
        files->add_row("Save keyboard shortcuts", "Use staged shortcuts or current account bindings", save_keys_);
        files->add_row("Save SzpontEdit defaults", "Preferences only; no documents, history or drafts", save_editor_);
        files->add_row("Save SzpontView defaults", "Zoom and slideshow only; no image history", save_viewer_);
        files->add_row("Save display mode", "Selected draft or current mode", save_screen_);
        files->add_dynamic_row([this] {
            return std::make_pair(tr("Mode in preset"), preset_capture_ ? mode_label(*preset_capture_) : "—");
        });
        save_screen_->on_toggled.connect([this](bool enabled) {
            preset_capture_.reset();
            if (enabled) {
                int i = mode_list_->selected();
                if (i >= 0 && size_t(i) < modes_.size() && capture_current(modes_[i]))
                    preset_capture_ = modes_[i];
                else {
                    save_screen_->set_checked(false, false);
                    refresh_modes();
                    set_status(tr("Display changed. Select the mode again or exclude it."), true);
                }
            }
            update();
        });
        auto create = button("Save as new");
        rename_preset_ = button("Rename");
        delete_preset_ = button("Delete");
        create->on_click.connect([this] { save_preset(false); });
        rename_preset_->on_click.connect([this] { save_preset(true); });
        delete_preset_->on_click.connect([this] {
            mode_dialog_->present(tr("Delete preset?"), selected_preset(), tr("Delete"),
                                  [this, file = preset_file_, generation = preset_generation_] {
                SettingsPresets::Result result;
                {
                    SettingsPresets::Store store;
                    if (!Named::open_store(store, false)) return set_status(tr("Presets busy or recovery incomplete. Refresh to retry."), true);
                    result = store.move(file, {}, true, generation);
                }
                finish_preset(result, {});
            });
        });
        preset_list_->on_selected.connect([this](int) {
            SettingsPresets::Store store;
            select_preset(Named::open_store(store, false) ? &store : nullptr);
        });
        files->add_full_widget(dir_actions({create, rename_preset_, delete_preset_}), 38);
        auto compare = std::make_shared<SectionCard>("Sections to load", "Current draft → selection. Apply saves all pending changes.");
        comparison_card_ = compare;
        differences_only_ = button("Select differences only");
        refresh_comparison_ = button("Refresh comparison");
        compare->add_full_widget(overview_, 280);
        compare->add_row("Conflicts only", "Missing resources and draft conflicts", conflicts_only_);
        compare->add_full_widget(dir_actions({differences_only_, refresh_comparison_}), 38);
        conflicts_only_->on_toggled.connect([this](bool) { show_comparison(); });
        refresh_comparison_->on_click.connect([this] { refresh_comparison(); });
        auto regional_only = button("Select only regional settings");
        auto types_only = button("Keep only selected associations");
        auto narrow_selection = [this](bool regional) {
            std::fill(clips_.targets.begin(), clips_.targets.end(), Clips::Plan::skip);
            show_clips(clip_list_->selected());
            for (size_t i = 0; i < sections_.size(); ++i)
                sections_[i]->set_checked(regional && (i == SettingsPresets::Language || i == SettingsPresets::Layout ||
                                          i == SettingsPresets::Zone), false);
            for (auto toggle : {desktop_section_, include_screen_, include_shell_, include_emulator_, include_wallpaper_, include_viewer_, include_editor_, include_bookmarks_})
                toggle->set_checked(false, false);
            for (auto &field : workspace_fields_) field->set_checked(false, false);
            selected_rules_.clear();
            for (auto &row : folder_rows_) row.selected = false;
            for (auto &row : startup_rows_) row.selected = false;
            if (regional) for (auto &row : mime_preview_.rows) row.selected = false;
            preview_preset();
        };
        regional_only->on_click.connect([narrow_selection] { narrow_selection(true); });
        types_only->on_click.connect([narrow_selection] { narrow_selection(false); });
        differences_only_->on_click.connect([this, narrow_selection] {
            if (!portable_ || saving_) return;
            if (!comparison_.revisions.stable()) return set_status(tr(stale_comparison), true);
            narrow_selection(false);
            include_wallpaper_->set_checked(backup_preview_->source().embedded && !comparison_.identical_image, false);
            show_comparison(true);
            preview_preset();
        });
        preview_types_->on_click.connect([this, narrow_selection] {
            if (preview_preset_types()) narrow_selection(false);
        });
        compare->add_full_widget(regional_only, 38);
        for (size_t i = 0; i < sections_.size(); ++i) {
            sections_[i] = std::make_shared<Switch>("", true);
            sections_[i]->on_toggled.connect([this](bool) { preview_preset(); });
            compare->add_row(SettingsPresets::sections[i], i == SettingsPresets::Input ? "Screen power" : "", sections_[i]);
        }
        include_editor_->on_toggled.connect([this](bool) { preview_preset(); });
        compare->add_row("Include SzpontEdit defaults", "Takes effect when SzpontEdit restarts", include_editor_);
        compare->add_dynamic_row([this] {
            return std::make_pair(tr("Current"), !backup_editor_ ? tr("No SzpontEdit defaults in this selection.") :
                !editor_readable_ ? tr(editor_error) : editor_label(editor_base_.values));
        });
        compare->add_dynamic_row([this] {
            return std::make_pair(tr(editor_draft_ ? "Staged" : portable_ ? "Settings backup" : "Preset"), editor_draft_ ?
                editor_label(editor_draft_->desired) : backup_editor_ ? editor_label(*backup_editor_) : "—");
        });
        include_viewer_->on_toggled.connect([this](bool) { preview_preset(); });
        compare->add_row("Include SzpontView defaults", "Takes effect when SzpontView restarts", include_viewer_);
        compare->add_full_widget(viewer_summary_, 32);
        compare->add_row("Directory bookmarks", "Merge into Szponter and file pickers", include_bookmarks_);
        compare->add_row("Replace bookmarks", "Remove local entries outside the selection", replace_bookmarks_);
        compare->add_full_widget(bookmark_list_, 180);
        compare->add_row("Include selected bookmark", "A conflict requires approval to bind the current folder", include_place_);
        bookmark_list_->on_selected.connect([this](int) { sync_place(); });
        include_bookmarks_->on_toggled.connect([this](bool) { preview_preset(); });
        replace_bookmarks_->on_toggled.connect([this](bool) { preview_preset(); });
        include_place_->on_toggled.connect([this](bool value) {
            auto row = selected_place();
            if (!row || !row->target.identity.filesystem) return;
            if (value) for (auto &other : bookmark_plan_.rows)
                if (other.target.path == row->target.path) other.selected = false;
            row->selected = value;
            preview_preset();
        });
        for (unsigned i = 0; i <= Desks::count; ++i) {
            auto field = workspace_fields_[i] = std::make_shared<Switch>("", false);
            field->on_toggled.connect([this](bool) { preview_preset(); });
            compare->add_dynamic_row([this, i] { return std::make_pair(workspace_label(i), workspace_detail(i)); }, field);
        }
        compare->add_full_widget(rule_imports_, 180);
        compare->add_row("Include selected rule", "Missing apps keep their assignments", include_rule_);
        rule_imports_->on_selected.connect([this](int) { sync_rule_import(); });
        include_rule_->on_toggled.connect([this](bool value) {
            int index = rule_imports_->selected();
            if (!backup_rules_ || index < 0 || size_t(index) >= preview_ids_.size()) return;
            const auto &id = preview_ids_[index];
            if (value) selected_rules_[id] = backup_rules_->at(id);
            else selected_rules_.erase(id);
            preview_preset();
        });
        compare->add_full_widget(shell_summary_, 32);
        include_shell_->on_toggled.connect([this](bool) { preview_preset(); });
        compare->add_row("Include shell preference", "Choose a local shell for new tabs", include_shell_);
        shell_target_->on_selected.connect([this](int) { preview_preset(); });
        compare->add_full_widget(shell_target_, 38);
        include_emulator_->on_toggled.connect([this](bool) { preview_preset(); });
        compare->add_row("Default terminal", "From restore point", include_emulator_);
        desktop_section_->on_toggled.connect([this](bool) { preview_preset(); });
        compare->add_row("Desktop", "Taskbar and pinned applications", desktop_section_);
        pin_mode_->on_selected.connect([this](int) { preview_preset(); });
        compare->add_full_widget(pin_mode_, 38);
        pin_comparison_->on_selected.connect([this](int) { sync_pin_actions(); });
        replacements_->on_selected.connect([this](int) { sync_pin_actions(); });
        compare->add_full_widget(pin_comparison_, 160);
        compare->add_full_widget(replacements_, 136);
        replace_pin_ = button("Replace");
        skip_pin_ = button("Skip");
        reset_pin_ = button("Reset");
        refresh_import_pins_ = button("Refresh");
        replace_pin_->on_click.connect([this] { change_pin(PinAction::Replace); });
        skip_pin_->on_click.connect([this] { change_pin(PinAction::Skip); });
        reset_pin_->on_click.connect([this] { change_pin(PinAction::Reset); });
        refresh_import_pins_->on_click.connect([this] { refresh_import_pins(); });
        compare->add_full_widget(dir_actions({replace_pin_, skip_pin_, reset_pin_, refresh_import_pins_}), 38);
        compare->add_full_widget(backup_preview_, 96);
        include_wallpaper_->on_toggled.connect([this](bool) { preview_preset(); });
        compare->add_row("Include custom wallpaper", "Save a private copy with Appearance", include_wallpaper_);
        compare->add_row("Display mapping", "Select a saved monitor, then a compatible local output or Skip.", nullptr);
        compare->add_full_widget(screen_comparison_, 148);
        screen_comparison_->on_selected.connect([this](int i) { show_screen_targets(i); });
        screen_targets_->on_selected.connect([this](int i) {
            int index = screen_comparison_->selected();
            if (saving_ || named_screen_ || index < 0 || size_t(index) >= assignments_.size() ||
                i < 0 || size_t(i) >= local_outputs_.size()) return;
            auto name = local_outputs_[i];
            for (auto &assigned : assignments_) if (assigned == name) assigned.clear();
            assignments_[index] = name;
            include_screen_->set_checked(false, false);
            preview_preset();
        });
        compare->add_full_widget(screen_targets_, 116);
        include_screen_->on_toggled.connect([this](bool) { preview_preset(); });
        compare->add_row("Include display mode", "Apply starts a 15-second preview", include_screen_);
        startup_comparison_->on_selected.connect([this](int) { sync_startup_switch(); });
        include_startup_->on_toggled.connect([this](bool checked) {
            auto row = selected_startup_row();
            if (!row || !row->selectable() || startup_drafts_.count(row->id)) return;
            row->selected = checked;
            preview_preset();
        });
        compare->add_full_widget(startup_comparison_, 180);
        compare->add_row("Include startup app", "Default uses this account's login default", include_startup_);
        mime_comparison_->on_selected.connect([this](int) { sync_mime_switch(); });
        include_mime_->on_toggled.connect([this](bool checked) {
            auto row = selected_comparison();
            if (!row || !row->available || !row->changed || app_drafts_.count(row->mime)) return;
            if (checked) {
                if (auto error = reviewed_handlers_[row->mime].inspect(*row, true)) {
                    preview_preset();
                    return set_status(row->mime + ": " + tr(error), true);
                }
            } else reviewed_handlers_.erase(row->mime);
            row->selected = checked;
            preview_preset();
        });
        compare->add_full_widget(mime_comparison_, 180);
        compare->add_row("Include selected file type", "Choose each association separately", include_mime_);
        compare->add_full_widget(types_only, 38);
        compare->add_full_widget(preview_types_, 38);
        auto undo_types = button("Review association history to undo changes");
        undo_types->on_click.connect([this] {
            select_tab(apps_tab_);
            scroll_->set_scroll_y(scroll_->max_scroll_y());
        });
        compare->add_full_widget(undo_types, 38);
        folder_comparison_->on_selected.connect([this](int) { sync_folder_switch(); });
        include_dir_->on_toggled.connect([this](bool checked) {
            int i = folder_comparison_->selected();
            if (!folder_editable(i)) return;
            auto &row = folder_rows_[i];
            row.selected = checked && row.target.matches();
            if (checked && !row.selected) {
                row.target.identity = {};
                set_status(tr(folder_error), true);
            }
            preview_preset();
        });
        map_folder_ = button("Choose folder");
        map_folder_->on_click.connect([this] {
            int i = folder_comparison_->selected();
            if (folder_editable(i)) browse_folder(i);
        });
        compare->add_full_widget(folder_comparison_, 180);
        compare->add_row("User Folders", "Choose a destination for external or missing folders.", map_folder_);
        compare->add_row("Include selected folder", "Changing a location does not move existing files.", include_dir_);
        compare->add_full_widget(differences_, 220);
        stage_preset_ = button("Load selected sections into draft");
        stage_preset_->on_click.connect([this] { load_preset(); });
        compare->add_full_widget(stage_preset_, 38);
        page->add_card(compare);
        page->add_card(files);
        pages_.push_back(page);
    }

    void filter_zones() {
        auto query = lower_str(trim(zone_search_->text()));
        std::replace(query.begin(), query.end(), ' ', '_');
        std::vector<ListEntry> rows;
        filtered_zones_.clear();
        int selected = -1;
        for (const auto &name : zones_) {
            bool system = name == ":/etc/localtime";
            if (!system && lower_str(name).find(query) == std::string::npos) continue;
            if (name == pending_region_.zone + 3) selected = static_cast<int>(rows.size());
            filtered_zones_.push_back(name);
            rows.push_back({system ? tr("System uses /etc/localtime") : name, {}, {}});
        }
        timezone_->set_entries(std::move(rows));
        timezone_->set_selected(selected, false);
    }

    std::shared_ptr<SectionCard> regions_card_;
    std::shared_ptr<ListBox> regions_list_{std::make_shared<ListBox>()};
    std::shared_ptr<TextBox> region_new_name_{std::make_shared<TextBox>()};
    std::shared_ptr<Switch> region_from_draft_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> region_compare_{std::make_shared<Switch>("", false)};
    RegionalProfiles::Values region_reference_{};
    std::array<std::shared_ptr<Switch>, RegionalProfiles::count> region_fields_;
    std::shared_ptr<Button> region_stage_, region_replace_, region_delete_;
    std::vector<std::string> region_names_;
    std::string region_name_;
    file_version_t regions_generation_{};
    FileSnapshot region_file_;
    RegionalProfiles::Values region_values_{};
    std::optional<RegionalProfiles::Undo> previous_region_;
    file_version_t region_history_{};
    std::shared_ptr<Switch> region_undo_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Button> region_apply_;
    session_settings_t region_disk_{};
    file_version_t region_parent_{}, region_version_{};
    RegionalProfiles::Values region_live_{};
    bool region_readable_{};
    unsigned region_rows_{};

    static RegionalProfiles::Values live_region(const session_settings_t &disk) {
        auto live = RegionalProfiles::values(session_settings(1));
        EffectiveSession::Keyboard keyboard;
        if (!keyboard.read()) {
            for (int i : {PROFILE_LAYOUT, PROFILE_REPEAT, PROFILE_DELAY, PROFILE_RATE}) live[i] = "?";
            return live;
        }
        const auto &c = keyboard.controls;
        live[PROFILE_LAYOUT] = keyboard.layout;
        live[PROFILE_REPEAT] = c.repeat ? "1" : "0";
        live[PROFILE_DELAY] = std::to_string(c.delay_ms);
        // Multiple rates can map to one X11 interval. Prefer the exact
        // account rate when it produces the observed interval.
        live[PROFILE_RATE] = c.interval_ms == session_repeat_interval(disk.input) ? std::to_string(disk.input.rate_hz) :
            c.interval_ms > 0 ? std::to_string((1000 + c.interval_ms / 2) / c.interval_ms) : "?";
        return live;
    }

    void read_region_state() {
        auto home = getenv("HOME");
        previous_region_.reset();
        region_history_ = {};
        SettingsJournal account;
        int fd = account.begin(false, ProfileIO::profile_directory(), XdgRegistry::defaults_path())
            ? session_lock_profile(home, LOCK_EX) : -1;
        session_update_t file{};
        region_disk_ = session_settings(1);
        region_readable_ = fd >= 0 && !session_begin_profile(home, fd, &file, &region_disk_) && session_matches(&file, &file.base);
        if (region_readable_) {
            RegionalProfiles::UndoJournal history;
            if (history.load(file, RegionalProfiles::values(region_disk_)) && !history.invalid) {
                previous_region_ = std::move(history.previous);
                region_history_ = history.revision();
            } else set_status(tr("Cannot verify regional undo history."), true);
        }
        if (!previous_region_) region_undo_->set_checked(false, false);
        if (fd >= 0) close(fd);
        account.release();
        region_parent_ = file.parent;
        region_version_ = file.base;
        region_live_ = live_region(region_disk_);
        if (!region_readable_) set_status(tr("Settings changed. Refresh and try again."), true);
    }

    void region_details() {
        if (!regions_card_ || active_tab_ != region_tab_) return;
        auto saved = RegionalProfiles::values(saved_region_), draft = RegionalProfiles::values(pending_region_);
        auto disk = RegionalProfiles::values(region_disk_);
        bool undo = region_undo_->is_checked() && previous_region_;
        bool valid = !region_values_[0].empty();
        const auto &target = undo ? previous_region_->before : region_values_;
        unsigned available = valid ? ~0u : 0;
        if (undo) available = region_readable_ && session_same_object(&previous_region_->parent, &region_parent_)
            ? previous_region_->available(disk, saved, draft, region_live_) & ~RegionalProfiles::unavailable(target) : 0;
        region_rows_ = 0;
        bool selected = false;
        for (int i = 0; i < RegionalProfiles::count; ++i) {
            auto &toggle = region_fields_[i];
            bool enabled = available & (1u << i);
            toggle->set_enabled(enabled);
            bool take = enabled && toggle->is_checked();
            selected |= take;
            if (take && target[i] != disk[i]) region_rows_ |= 1u << i;
            auto text = tr("Live: ") + region_live_[i] + tr("  ·  Saved: ") + (region_readable_ ? disk[i] : "?");
            auto extra = tr("Draft: ") + draft[i];
            if (!undo && region_compare_->is_checked()) extra += "  ·  " + region_reference_[i];
            if (enabled) extra += " → " + target[i];
            if (i == PROFILE_DELAY) extra += " ms";
            if (i == PROFILE_RATE) extra += " Hz";
            if (undo && !enabled) extra += tr("  ·  Protected");
            else if (take && target[i] != disk[i]) {
                extra += tr(i == PROFILE_LANGUAGE || i == PROFILE_ZONE ? "  ·  Now + next login" : "  ·  15 s trial");
            }
            regions_card_->set_detail(toggle.get(), text, extra);
        }
        region_undo_->set_enabled(previous_region_.has_value());
        region_compare_->set_enabled(!undo && (valid || region_compare_->is_checked()));
        region_stage_->set_enabled(!undo && valid && selected);
        region_apply_->set_enabled(region_readable_ && region_rows_);
        region_apply_->set_text(tr(undo ? "Undo selected changes" : "Switch selected fields now"));
        region_replace_->set_enabled(!undo && region_file_.base.filesystem);
        region_delete_->set_enabled(!undo && region_file_.base.filesystem);
    }

    void select_region(int index) {
        region_undo_->set_checked(false, false);
        read_region_state();
        region_file_ = {};
        region_values_ = {};
        region_name_.clear();
        if (index >= 0 && size_t(index) < region_names_.size()) {
            region_name_ = region_names_[index];
            SettingsPresets::Store store;
            if (!Regions::open_store(store, false) ||
                !store.current(regions_generation_) || !store.read(region_name_, region_file_)) {
                region_file_ = {};
                set_status(tr(SettingsPresets::io_error), true);
            } else if (!RegionalProfiles::decode(region_file_.data, region_values_))
                set_status(tr(SettingsPresets::invalid), true);
        }
        region_details();
    }

    void refresh_regions(std::string name) {
        region_compare_->set_checked(false, false);
        regions_card_->set_detail(region_compare_.get(), "Pin this profile, then select another");
        region_names_.clear();
        bool ok;
        {
            SettingsPresets::Store store;
            ok = Regions::open_store(store, true) && store.list(region_names_);
            regions_generation_ = ok ? store.generation : file_version_t{};
        }
        if (!ok) region_names_.clear();
        std::vector<ListEntry> rows;
        int index = region_names_.empty() ? -1 : 0;
        for (const auto &item : region_names_) {
            if (item == name) index = static_cast<int>(rows.size());
            rows.push_back({item, {}, {}});
        }
        if (rows.empty()) rows.push_back({tr(ok ? "No regional profiles." : SettingsPresets::io_error), {}, {}});
        regions_list_->set_entries(std::move(rows));
        regions_list_->set_selected(index, false);
        select_region(index);
    }

    enum class RegionEdit { Create, Replace, Delete };
    void edit_region(RegionEdit edit) {
        if (saving_ || recovering() || pending_mode_) return;
        auto name = edit == RegionEdit::Create ? trim(region_new_name_->text()) : region_name_;
        if (!SettingsPresets::valid_name(name)) return set_status(tr("Enter a valid preset name (1–64 bytes)."), true);
        if (edit == RegionEdit::Create && std::find(region_names_.begin(), region_names_.end(), name) != region_names_.end())
            return set_status(tr("Preset name already in use."), true);
        bool from_disk = edit != RegionEdit::Delete && !region_from_draft_->is_checked();
        if (from_disk && !region_readable_) return set_status(tr("Settings changed. Refresh and try again."), true);
        auto bytes = RegionalProfiles::encode(RegionalProfiles::values(from_disk ? region_disk_ : pending_region_));
        RegionalProfiles::Values checked;
        if (edit != RegionEdit::Delete && !RegionalProfiles::decode(bytes, checked))
            return set_status(tr("Invalid or unavailable"), true);
        auto perform = [this, edit, name, bytes, from_disk, source = region_file_, generation = regions_generation_] {
            using SettingsPresets::Result;
            if (saving_ || recovering()) return;
            Result result = Result::Rejected;
            {
                ProfileLock lock;
                if (from_disk) {
                    auto home = getenv("HOME");
                    lock.fd = session_lock_profile(home, LOCK_SH);
                    session_update_t file{};
                    auto now = session_settings(1);
                    if (lock.fd < 0 || session_begin_profile(home, lock.fd, &file, &now) ||
                        !session_same_object(&file.parent, &region_parent_) || !session_same_version(&file.base, &region_version_) ||
                        RegionalProfiles::encode(RegionalProfiles::values(now)) != bytes)
                        return set_status(tr("Settings changed. Refresh and try again."), true);
                }
                SettingsPresets::Store store;
                if (Regions::open_store(store, true)) {
                    if (edit == RegionEdit::Create) result = store.create(name, bytes, generation);
                    else if (edit == RegionEdit::Replace) result = store.update(name, source, bytes, generation);
                    else result = store.move(source, {}, true, generation);
                }
            }
            refresh_regions(name);
            if (result == Result::Committed) {
                if (edit == RegionEdit::Create) region_new_name_->set_text({});
                set_status(tr(edit == RegionEdit::Delete ? "Preset deleted." : "Preset saved."));
            } else set_status(tr(result == Result::Pending ? "Preset change recorded. Refresh to finish recovery." :
                result == Result::Published ? "Preset change published. Sync failed. Refresh to verify." : SettingsPresets::io_error), true);
        };
        if (edit == RegionEdit::Create) return perform();
        bool remove = edit == RegionEdit::Delete;
        mode_dialog_->present(tr(remove ? "Delete regional profile?" : "Replace regional profile?"), name,
                              tr(remove ? "Delete" : "Replace"), perform);
    }

    void stage_region(const RegionalProfiles::Values &values, unsigned mask) {
        if (saving_ || recovering() || !mask) return;
        auto next = pending_region_;
        if (!RegionalProfiles::merge(values, mask, next)) return set_status(tr("Invalid or unavailable"), true);
        for (int i = 0; i < RegionalProfiles::count; ++i)
            if (mask & (1u << i)) imported_fields_.erase(i);
        pending_region_ = next;
        sync_region();
        sync_display_input();
        region_changed();
        mark_dirty(false);
        set_status(tr("Fields copied to draft. Review changes before applying."));
    }

    void switch_region() {
        if (saving_ || recovering() || pending_mode_ || trial_launching_ || !region_readable_ || !region_rows_) return;
        bool undo = region_undo_->is_checked() && previous_region_;
        if (undo && (region_rows_ & ~previous_region_->available(RegionalProfiles::values(region_disk_),
                RegionalProfiles::values(saved_region_), RegionalProfiles::values(pending_region_), live_region(region_disk_)))) {
            read_region_state();
            region_details();
            return set_status(tr("Settings changed. Refresh and try again."), true);
        }
        RegionalProfiles::Selection selection{region_rows_, undo, region_parent_, region_version_, regions_generation_,
                                               region_name_, region_file_, region_history_};
        auto next = region_disk_;
        if (!RegionalProfiles::merge(undo ? previous_region_->before : region_values_, selection.rows, next))
            return set_status(tr("Invalid or unavailable"), true);
        auto fields = SettingsPresets::Draft{next, displayed_app_, saved_terminal_}.fields();
        std::string summary;
        for (int i = 0; i < RegionalProfiles::count; ++i) if (selection.rows & (1u << i)) {
            if (!summary.empty()) summary += " · ";
            summary += fields[i].value;
            if (i == PROFILE_DELAY) summary += " ms";
            if (i == PROFILE_RATE) summary += " Hz";
        }
        mode_dialog_->present(tr(undo ? "Undo selected changes" : "Switch selected fields now"),
            summary + tr("\nOnly changed rows replace draft values."), tr("Apply"),
            [this, selection, next, base = region_disk_, form = pending_region_, saved = saved_region_, live = region_live_] {
                if (saving_ || recovering() || pending_mode_ || migration_busy_ || trial_launching_ || shortcut_timer_) return;
                if (session_difference(&form, &pending_region_) || session_difference(&saved, &saved_region_) ||
                    live != live_region(base) || live != region_live_)
                    return set_status(tr("Settings changed. Refresh and try again."), true);
                if (!flush_draft()) return;
                invalidate_catalog();
                // A separate frozen transaction never stages the selection into
                // the form. Cancellation leaves every local field and guard intact.
                Transaction::Draft draft{};
                draft.generation = ++generation_;
                draft.session = true;
                draft.regional = selection;
                draft.saved_region_ = base;
                draft.pending_region_ = next;
                draft.form_region = form;
                draft.displays = X11Backend::instance().display_modes();
                session_choices_ = {};
                terminal_merge_ = {};
                appearance_merge_ = {};
                start_transaction(std::move(draft), false);
            });
    }

    void build_regions(const std::shared_ptr<TabPage> &page) {
        regions_card_ = std::make_shared<SectionCard>("Regional profiles", "Settings and clock change now. Sign in again for open apps.");
        auto action = [this](const char *label, auto callback) {
            auto control = button(label);
            control->on_click.connect(callback);
            regions_card_->add_full_widget(control, 36);
            return control;
        };
        regions_list_->on_selected.connect([this](int i) { select_region(i); });
        regions_card_->add_full_widget(regions_list_, 112);
        action("Refresh", [this] { refresh_regions(region_name_); });
        region_compare_->on_toggled.connect([this](bool enabled) {
            if (enabled) region_reference_ = region_values_;
            regions_card_->set_detail(region_compare_.get(), enabled ? region_name_ + " → " : "Pin this profile, then select another");
            region_details();
        });
        regions_card_->add_row("Compare two profiles", "Pin this profile, then select another", region_compare_);
        region_undo_->on_toggled.connect([this](bool) { read_region_state(); region_details(); });
        regions_card_->add_row("Preview undo of last switch", "Later disk and draft edits are protected.", region_undo_);
        auto fields = SettingsPresets::Draft{pending_region_, pending_app_, saved_terminal_}.fields();
        for (int i = 0; i < RegionalProfiles::count; ++i) {
            auto &toggle = region_fields_[i];
            toggle = std::make_shared<Switch>("", true);
            toggle->on_toggled.connect([this](bool) { region_details(); });
            regions_card_->add_row(fields[i].label, fields[i].value, toggle, 64);
        }
        region_apply_ = action("Switch selected fields now", [this] { switch_region(); });
        region_stage_ = action("Copy selected fields to draft", [this] {
            SettingsPresets::Store store;
            FileSnapshot fresh;
            if (!Regions::open_store(store, false) || !store.current(regions_generation_) ||
                !store.read(region_name_, fresh) || !fresh.matches(region_file_.base) || fresh.data != region_file_.data)
                return set_status(tr(SettingsPresets::io_error), true);
            unsigned mask = 0;
            for (int i = 0; i < RegionalProfiles::count; ++i) if (region_fields_[i]->is_checked()) mask |= 1u << i;
            stage_region(region_values_, mask);
        });
        action("Reset regional draft to saved settings", [this] { stage_region(RegionalProfiles::values(saved_region_), ~0u); });
        regions_card_->add_row("New profile name", "1–64 bytes", region_new_name_);
        regions_card_->add_row("Save from draft", "Off: use saved account settings", region_from_draft_);
        action("Create regional profile", [this] { edit_region(RegionEdit::Create); });
        region_replace_ = action("Update selected profile", [this] { edit_region(RegionEdit::Replace); });
        region_delete_ = action("Delete selected profile", [this] { edit_region(RegionEdit::Delete); });
        page->add_card(regions_card_);
    }

    std::shared_ptr<SectionCard> recovery_card_;
    std::shared_ptr<ListBox> recovery_list_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> recover_, delete_copy_;
    std::array<std::shared_ptr<Switch>, PROFILE_COUNT> recovery_fields_;
    std::vector<RegionalRecovery::Entry> recovery_entries_;
    RegionalRecovery::Preview recovery_;

    void preview_recovery(int index) {
        recovery_ = {};
        bool selected = index >= 0 && size_t(index) < recovery_entries_.size();
        bool ready = selected && recovery_.load(recovery_entries_[index]);
        if (selected && !ready) set_status(tr(backup_changed), true);
        for (auto &toggle : recovery_fields_) toggle->set_checked(false, false);
        update_recovery_details();
    }

    void update_recovery_details() {
        region_details();
        if (active_tab_ != region_tab_ || !recovery_card_) return;
        bool ready = !recovery_.entry.name.empty();
        auto saved = SettingsPresets::Draft{saved_region_, displayed_app_, saved_terminal_}.fields();
        auto draft = current_preset().fields();
        bool selected = false;
        for (int i = 0; i < PROFILE_COUNT; ++i) {
            auto &toggle = recovery_fields_[i];
            const auto &value = recovery_.values[i];
            toggle->set_enabled(ready && !value.empty());
            selected |= !value.empty() && toggle->is_checked();
            auto detail = saved[i].value;
            if (draft[i].value != detail) detail += " (" + draft[i].value + ")";
            if (ready) {
                detail += " → ";
                if (!value.empty()) detail += value;
                else if (!recovery_.occurrences[i]) detail += tr("Missing field");
                else if (recovery_.occurrences[i] > 1) detail += tr("Duplicate field");
                else detail += tr("Invalid or unavailable");
            }
            recovery_card_->set_detail(toggle.get(), detail);
        }
        recover_->set_enabled(selected);
        delete_copy_->set_enabled(ready);
    }

    void refresh_recovery() {
        bool ok = RegionalRecovery::list(recovery_entries_);
        std::vector<ListEntry> rows;
        for (const auto &entry : recovery_entries_) rows.push_back({entry.label(), {}, {}});
        if (rows.empty()) rows.push_back({tr(ok ? "No login backups." : "Cannot read login backups."), {}, {}});
        recovery_list_->set_entries(std::move(rows));
        int index = recovery_entries_.empty() ? -1 : 0;
        recovery_list_->set_selected(index, false);
        preview_recovery(index);
    }

    void stage_recovery() {
        if (saving_ || pending_mode_) return;
        RegionalRecovery::Preview fresh;
        if (!fresh.load(recovery_.entry) || fresh.values != recovery_.values) {
            refresh_recovery();
            return set_status(tr(backup_changed), true);
        }
        // Validate the entire draft with the login parser before changing controls.
        profile_repair_t proposed{};
        profile_values(proposed.values, pending_region_);
        bool chosen = false;
        for (int i = 0; i < PROFILE_COUNT; ++i) {
            if (!recovery_fields_[i]->is_checked() || fresh.values[i].empty()) continue;
            chosen = true;
            strcpy(proposed.values[i], fresh.values[i].c_str());
        }
        if (!chosen) return set_status(tr("Select fields to recover."), true);
        session_settings_t next{};
        if (!profile_parse(&proposed, &next)) return set_status(tr("Invalid or unavailable"), true);
        auto source = std::make_shared<RegionalRecovery::Entry>(fresh.entry);
        for (int i = 0; i < PROFILE_COUNT; ++i) {
            if (!recovery_fields_[i]->is_checked() || fresh.values[i].empty()) continue;
            imported_fields_[i] = {fresh.values[i], source->path, source->version, {}, {}, false, source};
        }
        pending_region_ = next;
        for (auto &toggle : recovery_fields_) toggle->set_checked(false, false);
        sync_region();
        sync_display_input();
        region_changed();
        mark_dirty(false);
        set_status(tr("Fields copied to draft. Review changes before applying."));
    }

    void delete_recovery() {
        if (saving_ || pending_mode_ || recovery_.entry.name.empty()) return;
        auto entry = recovery_.entry;
        auto draft = current_preset().fields();
        auto saved = SettingsPresets::Draft{saved_region_, displayed_app_, saved_terminal_}.fields();
        for (const auto &[i, field] : imported_fields_)
            if (field.recovery && field.source == entry.path && field.value == draft[i].value &&
                field.value != saved[i].value) return set_status(tr("Apply or revert recovered fields first."), true);
        mode_dialog_->present(tr("Delete login backup?"), entry.label(), tr("Delete"), [this, entry] {
            if (saving_) return;
            bool ok = entry.erase();
            refresh_recovery();
            set_status(tr(ok ? "Login backup deleted." : "Cannot confirm deletion. Check the backup list."), !ok);
        });
    }

    void build_region_tab() {
        region_tab_ = static_cast<int>(pages_.size());
        auto page = std::make_shared<TabPage>("RegionPage");
        auto card = std::make_shared<SectionCard>("Language, time and keyboard",
            "Keyboard and clock change now. Sign in again for existing shells and apps.");
        language_->on_selected.connect([this](int i) {
            session_setting(&pending_region_, "LANG", i == 2 ? "pl_PL.UTF-8" : i == 1 ? "en_US.UTF-8" : "C.UTF-8");
            region_changed();
        });
        card->add_row("Language (UTF-8)", "C, en_US or pl_PL", language_);
        size_t count;
        zone_record_t *catalog = zone_catalog_load("", &count);
        zones_.emplace_back(":/etc/localtime");
        for (size_t i = 0; i < count; ++i) zones_.emplace_back(catalog[i].name);
        free(catalog);
        zone_search_->on_text_changed.connect([this](const std::string &) { filter_zones(); });
        timezone_->on_selected.connect([this](int i) {
            if (i < 0 || (size_t)i >= filtered_zones_.size()) return;
            if (!session_setting(&pending_region_, "TZ", filtered_zones_[i].c_str())) {
                filter_zones();
                set_status(tr("Time zone unavailable"));
                return;
            }
            region_changed();
        });
        card->add_row("Time zone", "System uses /etc/localtime", zone_search_);
        card->add_full_widget(timezone_, 158);
        keyboard_->set_options({"US", "PL"});
        keyboard_->on_selected.connect([this](int i) {
            session_setting(&pending_region_, "XKB_DEFAULT_LAYOUT", i ? "pl" : "us");
            region_changed();
        });
        card->add_row("XKB layout", "Polish: use AltGr for letters such as ą", keyboard_);
        page->add_card(card);
        build_regions(page);
        recovery_card_ = std::make_shared<SectionCard>("Login repair backups", "Saved (draft) → Backup. Select fields to recover.");
        recovery_list_->on_selected.connect([this](int i) { preview_recovery(i); });
        recovery_card_->add_full_widget(recovery_list_, 112);
        auto refresh = button("Refresh");
        refresh->on_click.connect([this] { refresh_recovery(); });
        recovery_card_->add_full_widget(refresh, 36);
        auto fields = SettingsPresets::Draft{pending_region_, pending_app_, saved_terminal_}.fields();
        for (int i = 0; i < PROFILE_COUNT; ++i) {
            recovery_fields_[i] = std::make_shared<Switch>("", false);
            recovery_fields_[i]->on_toggled.connect([this](bool) { update_recovery_details(); });
            recovery_card_->add_row(fields[i].label, fields[i].value, recovery_fields_[i]);
        }
        recover_ = button("Copy selected fields to draft");
        recover_->on_click.connect([this] { stage_recovery(); });
        recovery_card_->add_full_widget(recover_, 38);
        delete_copy_ = button("Delete login backup");
        delete_copy_->on_click.connect([this] { delete_recovery(); });
        recovery_card_->add_full_widget(delete_copy_, 38);
        page->add_card(recovery_card_);
        pages_.push_back(page);
    }

    void region_changed() {
        schedule_draft();
        region_dirty_ = session_difference(&saved_region_, &pending_region_) & (SESSION_LANG | SESSION_LAYOUT | SESSION_ZONE);
        update_recovery_details();
        update();
    }

    static std::string power_label(int minutes) {
        return minutes ? std::to_string(minutes) + " min" : tr("Never");
    }

    static std::string delay_label(session_input_t input) {
        return std::to_string(input.delay_ms) + tr(" ms before first repeat");
    }

    static std::string rate_label(session_input_t input) {
        return std::to_string(input.rate_hz) + tr(" repeats per second");
    }

    bool display_input_changed() const {
        return session_difference(&pending_region_, &saved_region_) &
               (SESSION_REPEAT | SESSION_DELAY | SESSION_RATE | SESSION_ACCEL | SESSION_THRESHOLD | SESSION_DPMS);
    }

    void sync_display_input() {
        power_timeout_->set_selected(session_dpms_index(pending_region_.dpms_minutes), false);
        const auto &input = pending_region_.input;
        kbd_repeat_switch_->set_checked(input.repeat, false);
        delay_slider_->set_value(input.delay_ms);
        rate_slider_->set_value(input.rate_hz);
        ptr_accel_slider_->set_value(input.acceleration);
        ptr_thresh_slider_->set_value(input.threshold);
        update_recovery_details();
    }

    void reset_region(const session_settings_t &source) {
        strcpy(pending_region_.lang, source.lang);
        strcpy(pending_region_.zone, source.zone);
        strcpy(pending_region_.layout, source.layout);
    }

    void sync_region() {
        language_->set_selected(!strcmp(pending_region_.lang, "LANG=pl_PL.UTF-8") ? 2 :
                                !strcmp(pending_region_.lang, "LANG=en_US.UTF-8") ? 1 : 0, false);
        zone_search_->set_text("");
        filter_zones();
        keyboard_->set_selected(!strcmp(session_layout(&pending_region_), "pl"), false);
        region_dirty_ = false;
        update_recovery_details();
    }

    void sync_controls_from_state() {
        reload_configs(HostFile, LoginFile);
        sync_region();
        sync_display_input();
        sync_appearance();
        sys_dirty_ = false;
    }

    void wallpaper_copy_option(bool custom) {
        auto dir = wallpaper_directory();
        bool available = custom && !dir.empty() && pending_app_.wallpaper.substr(0, pending_app_.wallpaper.rfind('/')) != dir;
        wall_copy_->set_checked(false, false);
        wall_copy_->set_enabled(available);
    }

    void select_wallpaper(const std::string &path, bool custom = false) {
        pending_app_.wallpaper = path;
        wallpaper_copy_option(custom);
        wallpaper_edited_ = true;
        wall_preview_->set_path(path, pending_app_.theme);
        set_status({});
        mark_dirty();
    }

    void sync_appearance() {
        syncing_appearance_ = true;
        int theme_idx = 0;
        for (size_t i = 0; i < themes_list_.size(); ++i) {
            if (themes_list_[i].id == pending_app_.theme) { theme_idx = static_cast<int>(i); break; }
        }
        theme_listbox_->set_selected(theme_idx, false);

        int acc_idx = 0;
        if (pending_app_.accent == "turquoise") acc_idx = 1;
        else if (pending_app_.accent == "emerald") acc_idx = 2;
        else if (pending_app_.accent == "cyan") acc_idx = 3;
        else if (pending_app_.accent == "teal") acc_idx = 4;
        accent_seg_->set_selected(acc_idx, false);

        int scale_idx = 0;
        if (pending_app_.scale == 125) scale_idx = 1;
        else if (pending_app_.scale == 150) scale_idx = 2;
        else if (pending_app_.scale == 200) scale_idx = 3;
        scale_seg_->set_selected(scale_idx, false);

        int wp_idx = -1;
        if (pending_app_.wallpaper.empty() || pending_app_.wallpaper == "auto") wp_idx = 0;
        else if (pending_app_.wallpaper == "/usr/share/artwork/szpont-dark.png") wp_idx = 1;
        else if (pending_app_.wallpaper == "/usr/share/artwork/szpont-light.png") wp_idx = 2;
        else if (pending_app_.wallpaper == "/usr/share/artwork/wallpaper.jpg") wp_idx = 3;
        if (wp_idx >= 0) wall_preset_seg_->set_selected(wp_idx, false);
        wallpaper_copy_option(wp_idx < 0);
        wallpaper_edited_ = wall_preview_->source().embedded &&
                            pending_app_.wallpaper == wall_preview_->source().destination &&
                            pending_app_.wallpaper != displayed_app_.wallpaper;
        if (wallpaper_edited_) wall_copy_->set_checked(true, false);
        else wall_preview_->set_path(pending_app_.wallpaper, pending_app_.theme);

        taskbar_align_seg_->set_selected(pending_app_.taskbar_align == "left" ? 1 : 0, false);
        panel_height_slider_->set_value(static_cast<float>(std::clamp(pending_app_.panel_height, 34, 64)));

        refresh_pins(0);

        int rad_idx = 2;
        if (pending_app_.window_radius == 0) rad_idx = 0;
        else if (pending_app_.window_radius <= 4) rad_idx = 1;
        else if (pending_app_.window_radius <= 8) rad_idx = 2;
        else if (pending_app_.window_radius <= 12) rad_idx = 3;
        else rad_idx = 4;
        radius_seg_->set_selected(rad_idx, false);
        border_seg_->set_selected(std::clamp(pending_app_.border_width, 0, 3), false);

        dirty_ = false;
        syncing_appearance_ = false;
        update();
    }

    void reset_defaults() {
        if (pending_mode_ || saving_) return;
        if (active_tab_ == privacy_tab_) {
            clipboard_notice_ = ClipboardNotice::Normal;
            return refresh_clipboard();
        }
        if (active_tab_ == effective_tab_) return select_tab(effective_tab_);
        if (active_tab_ == review_tab_) {
            for (auto &[section, toggle] : review_switches_) toggle->set_checked(true, false);
            for (auto &[key, row] : candidates_) row.include->set_checked(true, false);
            return;
        }
        if (active_tab_ == presets_tab_) {
            if (browse_index_ >= 0) select_tab(presets_tab_);
            refresh_backup();
            refresh_history();
            if (portable_) return refresh_import_pins();
            return reload_presets(selected_preset());
        }
        if (active_tab_ == dirs_tab_) {
            if (dirs_loading_ || migration_.pending() || !config_base_[DirsFile].readable) return;
            if (browse_index_ >= 0) select_tab(dirs_tab_);
            for (int i = 0; i < DirCount; ++i) dir_boxes_[i]->set_text(dir_defaults_[i]);
            dirs_page_->update();
            mark_dirty(false);
            set_status(tr("System defaults loaded. Click Apply to save."));
            return;
        }
        if (active_tab_ == startup_tab_) {
            return reset_startup();
        }
        if (active_tab_ == terminal_tab_) {
            terminal_.load(TerminalProfile{});
            preview_terminal();
            mark_dirty(false);
            set_status(tr("Terminal defaults loaded. Click Apply to save."));
            return;
        }
        if (active_tab_ == apps_tab_) {
            if (editing_emulator_) return choose_emulator(0);
            const auto &marks = mime_types_->selected_indices();
            if (marks.empty()) return set_status(tr("Select at least one type."), true);
            if (app_versions_.empty()) return refresh_catalog();
            if (catalog_discard_) invalidate_catalog();
            for (int i : marks) stage_app(XdgRegistry::document_types()[i], {});
            show_apps();
            set_status(tr("Pending: restore inheritance for ") + std::to_string(marks.size()));
            mark_dirty(false);
            return;
        }
        if (active_tab_ == display_tab_) {
            pending_region_.input = session_input_defaults();
            pending_region_.dpms_minutes = SESSION_DPMS_DEFAULT;
            sync_display_input();
            schedule_draft();
            set_status(tr("Screen power and input defaults loaded. Click Apply to save."));
            update();
            return;
        }
        if (active_tab_ == region_tab_) {
            reset_region(session_settings(0));
            sync_region();
            region_changed();
            set_status(tr("System defaults loaded. Click Apply to save."));
            return;
        }
        refresh_catalog(false, true);
    }

    void apply_appearance_defaults() {
        pending_app_ = Appearance{};
        pending_app_.theme = "dark";
        pending_app_.scale = 100;
        pending_app_.wallpaper = "auto";
        pending_app_.taskbar_align = "center";
        auto defaults = SzpontDesktop::DesktopConfig{}.pinned_apps;
        for (const auto &id : pin_ids_) {
            const auto *app = XdgRegistry::find_by_id(catalog_, id);
            if ((!app || app->id != id) && std::find(defaults.begin(), defaults.end(), id) == defaults.end())
                defaults.push_back(id);
        }
        pending_app_.pinned_apps = join_csv(defaults);
        pending_app_.has_pinned_apps = true;
        pending_app_.accent = "auto";
        pending_app_.panel_height = 48;
        pending_app_.window_radius = 8;
        pending_app_.border_width = 1;
        sync_appearance();
        wallpaper_edited_ = true;
        mark_dirty();
        set_status(tr("Defaults loaded. Click Apply to save."));
    }

    enum Section : unsigned {
        Look = 1, Term = 2, Region = 4, Input = 8, Screen = 16, Startup = 32,
        Apps = 64, Folders = 128, Services = 256, Login = 512, Repairs = 1024, Viewer = 2048, Workspaces = 4096, Editor = 8192,
        DirectoryPlaces = 16384, Assignments = 32768, SnippetSection = 65536, LauncherSection = 131072,
        FileSearchSection = 262144, TermSearchSection = 524288, ShortcutSection = 1048576
    };
    static Section catalog_section(Searches::App app) { return app == Searches::Files ? FileSearchSection : TermSearchSection; }
    void reset_catalog(Searches::App app) {
        catalogs_[app].draft.reset();
        catalogs_[app].guard = {};
        read_catalog(app);
    }
    int review_tab_{-1};
    unsigned applying_{};
    std::map<Section, std::shared_ptr<Switch>> review_switches_;

    // These sections share one file. Keep the original merge base for every
    // excluded section, even when another session edited it during this save.
    static void copy_sections(session_settings_t &to, const session_settings_t &from, unsigned sections) {
        if (sections & Region) {
            strcpy(to.lang, from.lang);
            strcpy(to.zone, from.zone);
            strcpy(to.layout, from.layout);
        }
        if (sections & Input) to.input = from.input;
        if (sections & Screen) to.dpms_minutes = from.dpms_minutes;
    }

    using ConfigFields = std::array<std::map<int, std::string>, FileCount>;
    ConfigFields config_fields() const {
        ConfigFields fields;
        for (int key = DocumentsDir; key < FieldCount; ++key)
            fields[DirsFile][key] = dir_boxes_[key - DocumentsDir]->text();
        fields[HostFile] = {{Host, hostname_box_->text()}};
        fields[ResolverFile] = {{Primary, dns1_box_->text()}, {Secondary, dns2_box_->text()}};
        fields[ServicesFile] = {{Network, svc_net_switch_->is_checked() ? "true" : "false"},
                                {Httpd, svc_httpd_switch_->is_checked() ? "true" : "false"},
                                {Sshd, svc_sshd_switch_->is_checked() ? "true" : "false"}};
        fields[LoginFile] = {{Title, login_title_box_->text()}, {Username, login_user_box_->text()},
                             {AllowRoot, login_root_switch_->is_checked() ? "true" : "false"}};
        return fields;
    }

    unsigned selected_sections() const {
        unsigned mask = 0;
        for (auto &[section, toggle] : review_switches_)
            if (toggle->is_checked()) mask |= section;
        return mask;
    }

    static Section field_section(const SettingsPresets::Field &field) {
        if (field.section == SettingsPresets::Look) return Look;
        if (field.section == SettingsPresets::Terminal) return Term;
        if (field.section != SettingsPresets::Input) return Region;
        return std::string_view(field.label) == "Screen power" ? Screen : Input;
    }

    SettingsDraft::Store draft_store_;
    LatestWorker<SettingsDraft::Write> draft_worker_;
    uint64_t draft_revision_{};
    SettingsDraft::Edits interrupted_;
    TimerId draft_timer_{};
    bool draft_ready_{};
    std::string deferred_backup_;
    struct Candidate {
        Section section;
        std::shared_ptr<Switch> include;
        std::shared_ptr<SegmentedControl> conflict;
        bool needs_review{};
    };
    std::map<std::string, Candidate> candidates_;
    ViewerTransfer::Section interrupted_viewer_;
    ViewerTransfer::Profile interrupted_viewer_base_;
    ImportField interrupted_editor_guard_, interrupted_viewer_guard_;

    static std::string preference_context(const ImportField &guard) {
        if (guard.preset_name.empty()) return {};
        SettingsDraft::Recipe recipe;
        recipe.text(guard.preset_name);
        recipe.version(guard.version);
        recipe.version(guard.profile.base);
        return recipe.bytes;
    }

    static ImportField preference_guard(const SettingsDraft::Edit &edit, bool editor, FileSnapshot profile) {
        if (edit.context.empty()) return {};
        SettingsDraft::Reader reader{edit.context};
        auto name = reader.text(64);
        auto version = reader.version();
        std::string path;
        if (!reader.matches(profile.base) || !reader.done() ||
            !Named::preference_source(name, version, editor, edit.value, path)) return {};
        ImportField guard{{}, path, version, std::move(profile)};
        guard.preset_name = name;
        return guard;
    }
    Desks::Snapshot interrupted_workspaces_;

    bool recovering() const { return !interrupted_.empty(); }

    bool draft_apps_read_{}, draft_startup_read_{};
    bool has_prefix(const std::string &prefix) const {
        auto it = interrupted_.lower_bound(prefix);
        return it != interrupted_.end() && it->first.rfind(prefix, 0) == 0;
    }

    static std::string encode_startup(StartupPreference value) {
        return std::to_string(value.enabled) + ':' + value.schedule.encode();
    }

    static std::optional<StartupPreference> decode_startup(std::string_view text, StartupSchedule fallback = {}) {
        if (text.empty() || (text[0] != '0' && text[0] != '1')) return {};
        if (text.size() > 1 && (text[1] != ':' || !fallback.parse(text.substr(2)))) return {};
        return StartupPreference{text[0] == '1', fallback};
    }

    static std::string startup_context(const XdgRegistry::AutostartEntry &entry) {
        // Detect a replacement command behind an unchanged on/off switch.
        const auto &app = startup_program(entry);
        std::string data = app.desktop_file + '\0' + app.exec + '\0' + app.try_exec + '\0' + app.path + '\0' +
                           std::to_string(app.terminal) + std::to_string(entry.user) + std::to_string(entry.default_enabled);
        return std::to_string(settings_hash(data.data(), data.size()));
    }

    static std::string association_base(const XdgRegistry::Version &version) {
        std::string stored;
        return version.stored_default(stored) ? stored : "Multiple or invalid defaults";
    }

    static std::string association_context(const AssociationIssues &issues, const XdgRegistry::Choices &inherited,
                                           const std::string &mime) {
        auto it = issues.find(mime);
        if (it == issues.end()) {
            auto choice = inherited.find(mime);
            return choice == inherited.end() ? std::string{} : "inherited:" + choice->second;
        }
        const auto &issue = it->second;
        return std::to_string(int(issue.issue)) + ':' + issue.stored + ':' + issue.effective;
    }

    static std::string config_context(const ConfigBase &base, int key) {
        // Distinguish an absent override from an explicit fallback, and an
        // unknown boolean spelling from a deliberate "false".
        if (!base.values[key]) return "absent";
        return *base.values[key] == base.displayed(key) ? "" : "raw:" + *base.values[key];
    }

    std::string emulator_value() const {
        return emulator_base_.records.empty() ? std::string{} : emulator_base_.records.back();
    }

    std::string emulator_context() const {
        std::string all;
        for (const auto &line : emulator_base_.records) all += line + '\0';
        return std::to_string(settings_hash(all.data(), all.size()));
    }

    static constexpr Section import_sections[] = {DirectoryPlaces, SnippetSection, LauncherSection,
                                                   FileSearchSection, TermSearchSection};
    static const char *import_key(Section section) {
        static_assert(std::size(import_sections) == std::size(SettingsDraft::imports));
        for (size_t i = 0; i < std::size(import_sections); ++i)
            if (section == import_sections[i]) return SettingsDraft::imports[i];
        return nullptr;
    }
    std::map<Section, SettingsDraft::Edit> review_imports_;
    struct RecoveredImports {
        std::optional<BookmarkImport> bookmarks;
        std::optional<ClipImport> snippets;
        std::optional<SearchImport> searches;
        std::array<std::optional<Searches::Edit>, Searches::Count> catalogs;
        std::array<ImportField, Searches::Count> guards{};
    } recovered_;

    bool recover_import(Section section, SettingsDraft::Source &source) {
        const auto &record = interrupted_.at(import_key(section));
        SettingsDraft::Reader reader{record.context};
        if (record.base != SzpontUI::ProfileIO::profile_directory() || record.base.empty() ||
            !source.load(record.value, reader, current_preset())) return false;
        ImportField guard{{}, source.path, source.version, {}};
        guard.recipe = record.context;
        if (section == DirectoryPlaces) {
            Places::Plan plan;
            if (!source.bookmarks(reader, bookmark_mapping(dirs_path_, selector_path_), plan)) return false;
            guard.profile = plan.base.file;
            recovered_.bookmarks = BookmarkImport{std::move(plan), std::move(guard)};
        } else if (section == SnippetSection) {
            ClipImport clips{};
            if (!source.snippets(reader, clips.base, clips.desired)) return false;
            guard.profile.path = clips.base.path();
            guard.profile.base = clips.base.revision;
            clips.guard = std::move(guard);
            recovered_.snippets = std::move(clips);
        } else if (section == LauncherSection) {
            Launcher::Edit edit;
            if (!source.queries(reader, edit)) return false;
            guard.profile = edit.content.empty() ? edit.base.defaults : edit.base.searches;
            recovered_.searches = SearchImport{std::move(edit), std::move(guard)};
        } else {
            auto app = section == FileSearchSection ? Searches::Files : Searches::Terminal;
            Searches::Edit edit;
            if (!source.catalog(reader, app, edit)) return false;
            guard.profile = edit.base.file;
            recovered_.guards[app] = std::move(guard);
            recovered_.catalogs[app] = std::move(edit);
        }
        return true;
    }

    void review_import(Section section) {
        auto it = review_imports_.find(section);
        if (it == review_imports_.end() || saving_) return;
        SettingsDraft::Reader reader{it->second.context};
        auto version = reader.version();
        bool history = reader.flag();
        FileSnapshot file;
        SettingsHistory::Local local;
        if (!reader.valid || !version.filesystem || !SettingsDraft::read_source(it->second.value, history, file, local))
            return set_status(tr("Backup unreadable or too large."), true);
        preview_backup(std::move(file), history ? std::optional{std::move(local)} : std::nullopt);
    }

    void summarize_import(const std::shared_ptr<SectionCard> &card, Section section) const {
        auto counts = [&](const char *label, size_t before, size_t after) {
            add_difference(card, tr(label), std::to_string(before), std::to_string(after));
        };
        if (section == DirectoryPlaces) {
            const auto &plan = recovered_.bookmarks->plan;
            counts(plan.replace ? "Replace bookmarks" : "Merge bookmarks", plan.base.entries.size(), plan.result().size());
        } else if (section == SnippetSection) {
            const auto &clips = *recovered_.snippets;
            counts("Pinned snippets", clips.base.entries.size(), clips.desired.size());
        } else if (section == LauncherSection) {
            const auto &edit = recovered_.searches->edit;
            if (!edit.scope.empty()) add_difference(card, tr("Default launcher scope"), tr(edit.base.scope), tr(edit.scope));
            if (!edit.content.empty()) {
                Launcher::Catalog::List next;
                Launcher::Catalog::decode(edit.content, next);
                counts("Desktop searches", edit.base.entries.size(), next.size());
            }
        } else {
            auto app = section == FileSearchSection ? Searches::Files : Searches::Terminal;
            const auto &edit = *recovered_.catalogs[app];
            size_t before = edit.base.files.size() + edit.base.terminal.size();
            size_t added = std::count_if(edit.rows.begin(), edit.rows.end(), [&](const auto &r) {
                return r.selected && !edit.conflict(r.name);
            });
            counts(edit.full ? "Restore entire catalog" : section_title(section), before, edit.full ? edit.rows.size() : before + added);
        }
    }

    SettingsDraft::Edits draft_edits() const {
        SettingsDraft::Edits edits;
        for (const auto &[section, edit] : review_imports_) edits[import_key(section)] = edit;
        auto save_import = [&](Section section, const ImportField &guard) {
            edits[import_key(section)] = {guard.profile.path.substr(0, guard.profile.path.rfind('/')), guard.source, guard.recipe};
        };
        if (bookmark_draft_) save_import(DirectoryPlaces, bookmark_draft_->guard);
        if (clip_draft_) save_import(SnippetSection, clip_draft_->guard);
        if (search_draft_) save_import(LauncherSection, search_draft_->guard);
        for (auto app : Searches::apps) if (catalogs_[app].draft) save_import(catalog_section(app), catalogs_[app].guard);
        if (shortcut_draft_) shortcut_draft_->append(edits);
        auto base = SettingsPresets::Draft{saved_region_, displayed_app_, saved_terminal_}.fields();
        auto fields = current_preset().fields();
        for (size_t i = 0; i < fields.size(); ++i) {
            if (fields[i].value != base[i].value)
                edits[fields[i].label] = {base[i].value, fields[i].value, {}};
        }
        if (wallpaper_edited_ && wall_copy_->is_checked())
            edits["copy"] = {"0", "1", pending_app_.wallpaper};
        for (const auto &[mime, id] : app_drafts_)
            edits["mime:" + mime] = {association_base(app_base_.at(mime)), id.empty() ? id : id + ".desktop",
                                     association_context(repairs_, inherited_base_, mime)};
        if (emulator_draft_) edits["emulator"] = {emulator_value(), *emulator_draft_, emulator_context()};
        for (const auto &[id, value] : startup_drafts_)
            if (auto entry = find_startup(startup_entries_, id))
                edits["start:" + id] = {encode_startup(startup_saved(*entry)), encode_startup(value), startup_context(*entry)};
        if (editor_draft_) edits["editor"] = {editor_draft_->base.values, editor_draft_->desired, preference_context(editor_draft_->guard)};
        if (viewer_draft_) edits["viewer"] = {ViewerTransfer::bytes(viewer_draft_->base.values),
                                             ViewerTransfer::bytes(viewer_draft_->desired), preference_context(viewer_draft_->guard)};
        // One-byte tag leaves room for a full 255-byte WM_CLASS in a draft key.
        for (const auto &[id, target] : rule_edit_.changes)
            edits["@" + id] = {std::to_string(Rules::get(rule_edit_.base.values, id)), std::to_string(target), {}};
        if (workspace_draft_) {
            const auto &edit = *workspace_draft_;
            for (unsigned i = 0; i <= Desks::count; ++i)
                if (edit.base.differs(edit.desired, i))
                    edits[workspace_key(i)] = {edit.base.values().field(i), edit.desired.field(i), {}};
        }
        auto configs = config_fields();
        for (int file = 0; file < FileCount; ++file) {
            if (!config_base_[file].readable || (file != DirsFile && geteuid())) continue;
            for (const auto &[key, value] : configs[file]) {
                auto old = config_base_[file].displayed(key);
                if (old != value) edits["config:" + std::string(field_names[key])] = {old, value,
                    config_context(config_base_[file], key)};
            }
        }
        // Freeze the proposal, never the live state of a temporary RandR trial.
        if (!mode_key_.empty() && imported_screen_) {
            edits["mode"] = {imported_screen_->current.key, mode_key_, screen_context(*imported_screen_)};
            size_t index = 0;
            for (const auto &r : imported_screen_->others) {
                ScreenImport entry{imported_screen_->field, r.current, r.target};
                edits["mode:" + std::to_string(++index)] = {r.current.key, r.target.key, screen_context(entry)};
            }
        }
        return edits;
    }

    // Establish a write barrier before Apply, explicit discard and close. A
    // queued snapshot must never resurrect fields removed by that operation.
    void drain_draft() {
        ++draft_revision_;
        if (draft_timer_) Application::instance()->cancel_timer(draft_timer_);
        draft_timer_ = 0;
        draft_worker_.cancel_pending();
        draft_worker_.wait_idle();
    }

    void draft_failed() {
        set_status(tr("Cannot update recovery draft."), true);
        if (!draft_timer_) schedule_draft(5000);
    }

    bool flush_draft() {
        if (wallpaper_only_) return true;
        if (!draft_ready_ || recovering() || saving_) return false;
        drain_draft();
        if (draft_store_.save(draft_edits())) return true;
        draft_failed();
        return false;
    }

    void schedule_draft(int delay = 450) {
        if (!draft_ready_ || recovering()) return;
        if (draft_timer_) Application::instance()->cancel_timer(draft_timer_);
        draft_timer_ = Application::instance()->set_timeout(delay, [this] {
            draft_timer_ = 0;
            if (saving_) schedule_draft();
            else if (draft_worker_.fd() >= 0)
                draft_worker_.submit({++draft_revision_, &draft_store_, draft_edits()});
            else flush_draft();
        });
    }

    static const char *section_title(Section section) {
        for (auto app : Searches::apps) if (section == catalog_section(app)) return Searches::titles[app];
        if (section == LauncherSection) return "Desktop searches";
        if (section == SnippetSection) return "Pinned snippets";
        if (section == DirectoryPlaces) return "Directory bookmarks";
        if (section == Editor) return "SzpontEdit";
        if (section == Workspaces) return "Workspaces";
        if (section == ShortcutSection) return "Keyboard shortcuts";
        if (section == Assignments) return "Workspace rules";
        return section == Look ? "Appearance" : section == Term ? "Terminal" :
            section == Region ? "Region & Language" : section == Input ? "Keyboard & Pointer" :
            section == Screen ? "Screen" : section == Startup ? "Startup Apps" :
            section == Repairs ? "Repair defaults" : section == Apps ? "Default Apps" : section == Folders ? "User Folders" :
            section == Viewer ? "SzpontView" : section == Services ? "Network" : "Display Manager (/etc/szpontlogin.conf)";
    }

    void build_interrupted() {
        auto page = pages_[review_tab_] = std::make_shared<TabPage>("DraftRecovery");
        review_switches_.clear();
        candidates_.clear();
        if (dirs_loading_ || migration_busy_ || catalog_pending_) {
            page->add_card(std::make_shared<SectionCard>("Interrupted draft", migration_busy_ ? "Checking folder move…" :
                dirs_loading_ ? "Loading folders…" : "Loading applications…"));
            return;
        }
        // Resolve the filesystem journal before comparing the draft with disk.
        // The saved draft stays untouched until the refreshed profile is ready.
        if (migration_.pending()) {
            auto card = std::make_shared<SectionCard>(move_phase(), "Finish the move first. Your draft is saved.");
            auto resume = std::make_shared<Button>(tr("Resume move"));
            auto check = std::make_shared<Button>(tr("Check status"));
            check->on_click.connect([this] {
                reload_dirs();
                run_migration(MoveAction::Status);
            });
            resume->on_click.connect([this] { confirm_migration(false); });
            if (migration_.can_rollback()) {
                auto undo = std::make_shared<Button>(tr("Undo move"));
                undo->on_click.connect([this] { confirm_migration(true); });
                card->add_full_widget(dir_actions({check, undo, resume}), 36);
            } else card->add_full_widget(dir_actions({check, resume}), 36);
            for (const auto &change : migration_.changes)
                add_difference(card, move_assignment(change), change.from, change.to);
            page->add_card(card);
            return;
        }
        auto intro = std::make_shared<SectionCard>("Interrupted draft", "Restore checked fields to review. Unchecked changes will be discarded.");
        page->add_card(intro);
        std::map<Section, std::shared_ptr<SectionCard>> cards;
        size_t known = 0;
        recovered_ = {};
        SettingsDraft::Source source;
        for (auto section : import_sections) {
            auto key = import_key(section);
            auto it = interrupted_.find(key);
            if (it == interrupted_.end()) continue;
            ++known;
            auto &row = candidates_[key];
            row.section = section;
            row.needs_review = !recover_import(section, source);
            auto card = std::make_shared<SectionCard>(section_title(section), row.needs_review ?
                "Backup, profile or folder changed. Review the import again." : "Restore only stages changes. Apply saves them.");
            row.include = review_switches_[section] = std::make_shared<Switch>("", true);
            card->add_row(row.needs_review ? "Keep for review" : "Include section", it->second.value, row.include);
            if (!row.needs_review) summarize_import(card, section);
            page->add_card(card);
        }
        auto offer = [&](const std::string &key, Section section, std::string label, std::string current,
                         std::string context = {}) {
            auto it = interrupted_.find(key);
            if (it == interrupted_.end()) return;
            const auto &edit = it->second;
            ++known;
            if (current == edit.value && section != Screen) return;
            bool conflict = edit.base != current || edit.context != context;
            auto &card = cards[section];
            if (!card) {
                card = std::make_shared<SectionCard>(section_title(section), "Current → Draft");
                auto toggle = review_switches_[section] = std::make_shared<Switch>("", true);
                card->add_row("Include section", {}, toggle);
                page->add_card(card);
            }
            auto &row = candidates_[key];
            row.section = section;
            row.include = std::make_shared<Switch>("", true);
            card->add_row("Include field", label, row.include);
            if (conflict) label = tr("Conflict: ") + label;
            if (auto mode = interrupted_screens_.find(key); mode != interrupted_screens_.end())
                add_difference(card, label, mode_label(mode->second.current), mode_label(mode->second.target));
            else if (key.rfind("mime:", 0) == 0 && current.empty()) {
                auto inherited = interrupted_defaults_.find(key.substr(5));
                auto effective = inherited == interrupted_defaults_.end() ? std::string{} : inherited->second;
                add_difference(card, label, tr("Inherited") + (effective.empty() ? "" : " · " + effective), edit.value);
            } else if (section == Viewer)
                add_difference(card, label, viewer_label(interrupted_viewer_base_.values), viewer_label(*interrupted_viewer_));
            else if (section == Editor)
                add_difference(card, label, editor_label(current), editor_label(edit.value));
            else if (section == Startup && edit.value.size() > 1)
                add_difference(card, label, startup_label(*decode_startup(current)), startup_label(*decode_startup(edit.value)));
            else if (section == Startup || key == "copy")
                add_difference(card, label, tr(current == "1" ? "On" : "Off"), tr(edit.value == "1" ? "On" : "Off"));
            else {
                if (conflict && edit.base != current)
                    card->add_dynamic_row([base = edit.base] { return std::make_pair(tr("Before interruption"), base.empty() ? "—" : base); });
                add_difference(card, label, current, edit.value);
            }
            if (conflict) {
                row.conflict = std::make_shared<SegmentedControl>();
                row.conflict->set_options({tr("Choose version"), tr("Keep mine"), tr("Use external")});
                row.conflict->set_selected(0, false);
                card->add_full_widget(row.conflict, 36);
            }
        };
        auto preset = current_preset().fields();
        for (const auto &field : preset) offer(field.label, field_section(field), tr(field.label), field.value);
        interrupted_keys_ = {};
        if (has_prefix(SettingsDraft::shortcut_prefix) && interrupted_keys_.base.capture()) {
            SettingsPins::Preview menu;
            menu.scan();
            interrupted_keys_.apps.entries = std::move(menu.available);
            auto &edit = interrupted_keys_;
            edit.desired = edit.base.profile;
            for (size_t i = 0; i < edit.desired.keys.size(); ++i) {
                const auto &def = Keys::definitions[i];
                auto key = SettingsDraft::shortcut_key(def.id);
                auto it = interrupted_.find(key);
                if (it == interrupted_.end() || !edit.set(edit.desired, i, it->second.base) ||
                    !edit.set(edit.desired, i, it->second.value)) continue;
                if (def.action == Keys::Action::Launch && !edit.apps.entries.count(edit.desired.apps[def.index])) continue;
                offer(key, ShortcutSection, tr(def.label), edit.field(edit.base.profile, i), edit.context(i));
            }
        }
        interrupted_screens_.clear();
        refresh_modes();
        std::set<unsigned long> recovered_routes;
        for (size_t i = 0; i < SettingsTransfer::Screen::max_outputs; ++i) {
            auto key = i ? "mode:" + std::to_string(i) : std::string("mode");
            auto it = interrupted_.find(key);
            if (it == interrupted_.end()) continue;
            for (const auto &target : modes_) {
                if (target.key != it->second.value || it->second.context.rfind(target.monitor_id + '\n', 0) ||
                    !recovered_routes.insert(target.crtc).second) continue;
                if (auto selection = screen_selection(target, true)) {
                    interrupted_screens_[key] = *selection;
                    offer(key, Screen, tr("Resolution"), selection->current.key, screen_context(*selection));
                }
                break;
            }
        }
        if (auto it = interrupted_.find("copy"); it != interrupted_.end() && it->second.value == "1")
            offer("copy", Look, tr("Private wallpaper copy"), "0", interrupted_.count("Wallpaper") ?
                  interrupted_.at("Wallpaper").value : pending_app_.wallpaper);
        if (auto it = interrupted_.find("emulator"); emulator_ready_ && it != interrupted_.end()) {
            const auto &choice = it->second.value;
            if (choice.empty() || std::find(emulators_.begin(), emulators_.end(), choice) != emulators_.end())
                offer("emulator", Apps, tr("Default terminal"), emulator_value(), emulator_context());
        }
        for (const auto &[mime, version] : app_versions_) {
            auto key = "mime:" + mime;
            auto it = interrupted_.find(key);
            if (it == interrupted_.end()) continue;
            const auto &id = it->second.value;
            if (!id.empty() && (id.size() <= 8 || id.substr(id.size() - 8) != ".desktop" ||
                !XdgRegistry::valid_id(id.substr(0, id.size() - 8)))) continue;
            offer(key, issues_.count(mime) ? Repairs : Apps, mime, association_base(version),
                  association_context(issues_, interrupted_defaults_, mime));
        }
        for (const auto &entry : startup_entries_) {
            auto key = "start:" + entry.app.id;
            auto it = interrupted_.find(key);
            if (it == interrupted_.end()) continue;
            auto desired = decode_startup(it->second.value, entry.schedule);
            if (!desired || (!entry.editable && !(disable_only(entry) && !desired->enabled && desired->schedule == entry.schedule))) continue;
            auto saved = startup_saved(entry);
            offer(key, Startup, entry.app.id + " · " + startup_program(entry).exec,
                  it->second.value.size() == 1 ? std::to_string(saved.enabled) : encode_startup(saved), startup_context(entry));
        }
        if (has_prefix("@") && PlacementStore::read_rules(interrupted_rules_)) {
            auto valid = [](const std::string &s) { return s.size() == 1 && s[0] >= '0' && s[0] <= '0' + int(Rules::count); };
            for (const auto &[key, edit] : interrupted_) {
                if (key.front() != '@' || !Rules::valid_id(key.substr(1)) || !valid(edit.base) || !valid(edit.value)) continue;
                offer(key, Assignments, key.substr(1), std::to_string(Rules::get(interrupted_rules_.values, key.substr(1))));
            }
        }
        if (interrupted_workspaces_.capture()) {
            auto current = interrupted_workspaces_.values();
            auto checked = current;
            for (unsigned i = 0; i <= Desks::count; ++i) {
                auto key = workspace_key(i);
                auto it = interrupted_.find(key);
                if (it != interrupted_.end() && checked.set(i, it->second.base) && checked.set(i, it->second.value))
                    offer(key, Workspaces, workspace_label(i), current.field(i));
            }
        }
        if (auto it = interrupted_.find("editor"); it != interrupted_.end() && EditorTransfer::valid(it->second.value) &&
            EditorTransfer::valid(it->second.base) && EditorTransfer::capture(interrupted_editor_)) {
            interrupted_editor_guard_ = preference_guard(it->second, true, interrupted_editor_.file);
            offer("editor", Editor, "SzpontEdit", interrupted_editor_.values, preference_context(interrupted_editor_guard_));
        }
        if (auto it = interrupted_.find("viewer"); it != interrupted_.end()) {
            auto data = std::string(ViewerTransfer::header) + it->second.value;
            std::string_view tail(data);
            if (ViewerTransfer::consume(tail, interrupted_viewer_) && tail.empty() && interrupted_viewer_ &&
                ViewerTransfer::capture(interrupted_viewer_base_)) {
                FileSnapshot file;
                file.path = ViewerTransfer::path();
                file.base = interrupted_viewer_base_.version;
                interrupted_viewer_guard_ = preference_guard(it->second, false, file);
                offer("viewer", Viewer, "SzpontView", ViewerTransfer::bytes(interrupted_viewer_base_.values),
                      preference_context(interrupted_viewer_guard_));
            }
        }
        auto configs = config_fields();
        for (int file = 0; file < FileCount; ++file) {
            if (!config_base_[file].readable || (file != DirsFile && geteuid())) continue;
            for (const auto &[key, value] : configs[file])
                offer("config:" + std::string(field_names[key]), file == DirsFile ? Folders : file == LoginFile ? Login : Services,
                      tr(field_names[key]), value, config_context(config_base_[file], key));
        }
        if (known != interrupted_.size()) intro->add_row("Some entries are unavailable and will be skipped.", {}, nullptr);
        else if (candidates_.empty()) intro->add_row("No pending changes.", {}, nullptr);
    }

    void discard_interrupted() {
        mode_dialog_->present(tr("Discard interrupted draft?"), tr("This choice applies to all settings panels."),
            tr("Discard"), [this] {
                if (!draft_store_.save({})) return set_status(tr("Cannot update recovery draft."), true);
                finish_recovery();
            });
    }

    void finish_recovery() {
        recovered_ = {};
        interrupted_.clear();
        candidates_.clear();
        if (!repair_.id.empty()) startup_valid_ = false;
        select_tab(repair_.id.empty() ? review_tab_ : startup_tab_);
        set_status(has_changes() ? tr("Fields copied to draft. Review changes before applying.") : tr("Changes reverted."));
        flush_draft();
        if (!deferred_backup_.empty()) open_backup(deferred_backup_);
    }

    void restore_interrupted() {
        if (dirs_loading_ || migration_busy_ || catalog_pending_) return;
        if (migration_.pending()) return set_status(tr("Finish the move first. Your draft is saved."), true);
        if (!catalog_error_.empty()) return select_tab(review_tab_);
        if (!draft_store_.current()) return set_status(tr("Draft changed. Reopen Settings."), true);
        unsigned mask = selected_sections();
        if (!mask) return discard_interrupted();
        std::map<std::string, std::string> selected;
        for (const auto &[key, row] : candidates_) {
            if (!(mask & row.section) || !row.include->is_checked()) continue;
            if (row.conflict) {
                if (row.conflict->selected() == 2) continue;
                if (row.conflict->selected() != 1) return set_status(tr("Choose a version for each conflict."), true);
            }
            selected[key] = interrupted_.at(key).value;
        }
        auto fresh = [](const ImportField &guard) {
            return guard.source.empty() || settings_matches(guard.source.c_str(), &guard.version);
        };
        if ((selected.count("editor") && (!interrupted_editor_.matches() || !fresh(interrupted_editor_guard_))) ||
            (selected.count("viewer") && (!ViewerTransfer::matches(interrupted_viewer_base_) || !fresh(interrupted_viewer_guard_))))
            return select_tab(review_tab_);
        if (selected.empty()) return discard_interrupted();
        auto restore = [&](Section section) {
            auto key = import_key(section);
            return selected.count(key) && !candidates_.at(key).needs_review;
        };
        auto current = [](const ImportField &guard) {
            return settings_matches(guard.source.c_str(), &guard.version) && guard.profile.matches(guard.profile.base);
        };
        if ((restore(DirectoryPlaces) && (!current(recovered_.bookmarks->guard) ||
             !recovered_.bookmarks->plan.matches(bookmark_mapping(dirs_path_, selector_path_)))) ||
            (restore(SnippetSection) && (!current(recovered_.snippets->guard) || !recovered_.snippets->base.matches())) ||
            (restore(LauncherSection) && (!current(recovered_.searches->guard) || !recovered_.searches->edit.base.matches() ||
             !recovered_.searches->edit.current()))) return select_tab(review_tab_);
        for (auto app : Searches::apps) if (restore(catalog_section(app)) &&
            (!current(recovered_.guards[app]) || !recovered_.catalogs[app]->current())) return select_tab(review_tab_);
        std::optional<SettingsDraft::Shortcuts> shortcuts;
        for (size_t i = 0; i < std::size(Keys::definitions); ++i) {
            auto it = selected.find(SettingsDraft::shortcut_key(Keys::definitions[i].id));
            if (it == selected.end()) continue;
            if (!shortcuts) shortcuts = SettingsDraft::Shortcuts{interrupted_keys_.base, interrupted_keys_.base.profile, {}};
            if (!shortcuts->set(shortcuts->desired, i, it->second)) return set_status(tr(SettingsTransfer::invalid), true);
        }
        if (shortcuts) {
            // Validate the complete selection, allowing swaps but not half a swap.
            const auto &next = shortcuts->desired;
            for (size_t i = 0; i < next.keys.size(); ++i) {
                int other = next.conflict(i, Keys::parse(next.keys[i]));
                if (other >= 0) return set_status(tr("Shortcut already used by") + ": " + tr(Keys::definitions[other].label), true);
            }
            if (!shortcuts->bind(interrupted_keys_.apps.entries) || !shortcuts->current()) return select_tab(review_tab_);
        }
        std::optional<WorkspaceImport> workspaces;
        for (unsigned i = 0; i <= Desks::count; ++i) {
            auto it = selected.find(workspace_key(i));
            if (it == selected.end()) continue;
            if (!interrupted_workspaces_.matches()) return select_tab(review_tab_);
            if (!workspaces) workspaces = WorkspaceImport{interrupted_workspaces_, interrupted_workspaces_.values(), {}};
            if (!workspaces->desired.set(i, it->second)) return set_status(tr(SettingsTransfer::invalid), true);
        }
        if (selected.count("copy") && !selected.count("Wallpaper") &&
            interrupted_.at("copy").context != pending_app_.wallpaper)
            return set_status(tr("Select the wallpaper to copy."), true);
        auto fields = current_preset().fields();
        unsigned changed = 0;
        for (auto &field : fields) if (selected.count(field.label)) {
            field.value = selected.at(field.label);
            changed |= field_section(field);
        }
        SettingsPresets::Draft next;
        if (changed) {
            if (auto error = decode_preset(SettingsDraft::preset(fields), next)) return set_status(tr(error), true);
            if (selected.count("Pinned applications") && !next.look.has_pinned_apps &&
                !selected.count("Custom pins")) return set_status(tr("Select Custom pins to restore this list."), true);
            copy_sections(pending_region_, next.session, changed);
            sync_region();
            region_changed();
            sync_display_input();
            if (changed & Term) { terminal_.load(next.term); preview_terminal(); }
            if (changed & Look) { pending_app_ = next.look; sync_appearance(); }
        }
        bool copy = selected.count("copy") && interrupted_.at("copy").context == pending_app_.wallpaper;
        if (copy || selected.count("Wallpaper")) {
            select_wallpaper(pending_app_.wallpaper, true);
            wall_copy_->set_checked(copy, false);
        }
        std::optional<ScreenImport> recovered_screen;
        for (const auto &[key, entry] : interrupted_screens_) if (selected.count(key)) {
            if (!recovered_screen) recovered_screen = entry;
            else recovered_screen->others.push_back({entry.current, entry.target});
        }
        if (recovered_screen) {
            imported_screen_ = std::move(recovered_screen);
            imported_screen_->portable = true;
            mode_key_ = imported_screen_->target.key;
            refresh_modes();
        }
        if (selected.count("emulator")) emulator_draft_ = selected.at("emulator");
        for (const auto &[key, value] : selected) {
            if (key.rfind("mime:", 0) == 0) stage_app(key.substr(5), value.empty() ? value : value.substr(0, value.size() - 8));
            if (key.rfind("start:", 0) == 0) {
                auto id = key.substr(6);
                if (auto entry = find_startup(startup_entries_, id))
                    if (auto pref = decode_startup(value, entry->schedule)) startup_drafts_[id] = *pref;
            }
            if (key.front() == '@') rule_edit_.set(interrupted_rules_, key.substr(1), value[0] - '0');
        }
        if (selected.count("editor")) editor_draft_ = EditorImport{interrupted_editor_, selected.at("editor"), interrupted_editor_guard_};
        if (shortcuts && shortcuts->dirty()) {
            shortcut_base_ = shortcuts->base;
            shortcut_readable_ = true;
            shortcut_draft_ = std::move(shortcuts);
            read_shortcuts();
        }
        if (selected.count("viewer")) viewer_draft_ = ViewerImport{interrupted_viewer_base_, *interrupted_viewer_, interrupted_viewer_guard_};
        if (workspaces) workspace_draft_ = std::move(workspaces);
        for (auto section : import_sections) {
            auto key = import_key(section);
            if (selected.count(key) && !restore(section)) review_imports_[section] = interrupted_.at(key);
        }
        if (restore(DirectoryPlaces)) bookmark_draft_ = std::move(recovered_.bookmarks);
        if (restore(SnippetSection)) clip_draft_ = std::move(recovered_.snippets);
        if (restore(LauncherSection)) search_draft_ = std::move(recovered_.searches);
        for (auto app : Searches::apps) if (restore(catalog_section(app))) {
            catalogs_[app].draft = std::move(recovered_.catalogs[app]);
            catalogs_[app].guard = std::move(recovered_.guards[app]);
        }
        auto text = [&](int key, const std::shared_ptr<TextBox> &box) {
            auto it = selected.find("config:" + std::string(field_names[key]));
            if (it != selected.end()) box->set_text(it->second);
        };
        auto toggle = [&](int key, const std::shared_ptr<Switch> &box) {
            auto it = selected.find("config:" + std::string(field_names[key]));
            if (it != selected.end()) box->set_checked(it->second == "true", false);
        };
        text(Host, hostname_box_); text(Primary, dns1_box_); text(Secondary, dns2_box_);
        text(Title, login_title_box_); text(Username, login_user_box_);
        toggle(Network, svc_net_switch_); toggle(Httpd, svc_httpd_switch_); toggle(Sshd, svc_sshd_switch_);
        toggle(AllowRoot, login_root_switch_);
        for (int i = 0; i < DirCount; ++i) text(DocumentsDir + i, dir_boxes_[i]);
        sys_dirty_ = mask & Services;
        login_dirty_ = mask & Login;
        mark_dirty((changed & Look) || copy);
        show_startup_list();
        show_apps();
        show_emulators();
        finish_recovery();
    }

    static void add_difference(const std::shared_ptr<SectionCard> &card, const std::string &label,
                               std::string before, std::string after) {
        if (before.empty()) before = "—";
        if (after.empty()) after = "—";
        // Keep long paths and command lines inspectable without splitting UTF-8.
        std::string text = before + " → " + after;
        for (size_t pos = 0; pos < text.size();) {
            size_t end = std::min(pos + 48, text.size());
            while (end < text.size() && (text[end] & 0xc0) == 0x80) --end;
            if (end == pos) end = pos + 1;
            card->add_dynamic_row([label, value = text.substr(pos, end - pos)] {
                return std::make_pair(label, value);
            });
            pos = end;
        }
    }

    void build_review() {
        validate_trials();
        auto page = std::make_shared<TabPage>("ReviewPage");
        pages_[review_tab_] = page;
        review_switches_.clear();
        std::map<Section, std::shared_ptr<SectionCard>> cards;
        auto add = [&](Section section, std::string label, std::string before, std::string after) {
            auto &card = cards[section];
            if (!card) {
                card = std::make_shared<SectionCard>(section_title(section), "Saved → Draft");
                auto toggle = review_switches_[section] = std::make_shared<Switch>("", true);
                const char *note = section == Region || section == Folders ? "Sign in again for open apps." :
                    section == Startup || section == Login ? "Takes effect at next login." : "";
                card->add_row("Include section", note, toggle);
                page->add_card(card);
            }
            add_difference(card, label, before, after);
        };
        auto before = SettingsPresets::Draft{saved_region_, displayed_app_, saved_terminal_}.fields();
        auto after = current_preset().fields();
        for (const auto &[section, edit] : review_imports_) {
            auto card = cards[section] = std::make_shared<SectionCard>(section_title(section),
                "Backup, profile or folder changed. Review the import again.");
            auto toggle = review_switches_[section] = std::make_shared<Switch>("", false);
            card->add_row("Include section", edit.value, toggle);
            auto review = std::make_shared<Button>(tr("Review backup again"));
            review->on_click.connect([this, section] { review_import(section); });
            card->add_full_widget(review, 36);
            page->add_card(card);
        }
        if (shortcut_draft_) {
            const auto &edit = *shortcut_draft_;
            for (size_t i = 0; i < edit.desired.keys.size(); ++i) if (edit.changed(i))
                add(ShortcutSection, tr(Keys::definitions[i].label), edit.field(edit.base.profile, i), edit.field(edit.desired, i));
        }
        for (size_t i = 0; i < before.size(); ++i) {
            const auto &field = after[i];
            if (before[i].value == field.value) continue;
            add(field_section(field), tr(field.label), before[i].value, field.value);
        }
        if (wallpaper_edited_ && wall_copy_->is_checked())
            add(Look, tr("Private wallpaper copy"), tr("Off"), tr("On"));
        if (!mode_key_.empty()) {
            std::string current = tr("Unavailable"), next = imported_screen_ ? mode_label(imported_screen_->target) : mode_key_;
            for (const auto &target : modes_) {
                if (target.key != mode_key_ || (imported_screen_ && !same_mode(target, imported_screen_->target))) continue;
                next = mode_label(target);
                for (const auto &mode : modes_)
                    if (mode.current && mode.output == target.output) current = mode_label(mode);
                break;
            }
            add(Screen, tr("Resolution"), current, next);
            if (imported_screen_) for (auto &route : imported_screen_->others)
                add(Screen, tr("Resolution"), mode_label(route.current), mode_label(route.target));
        }
        for (auto &[id, value] : startup_drafts_) {
            auto base = find_startup(startup_entries_, id);
            add(Startup, id, base ? startup_label(startup_saved(*base)) : tr("(missing)"), startup_label(value));
        }
        for (auto &[mime, id] : app_drafts_) {
            auto label = mime;
            size_t launched = 0, total = 0;
            for (const auto &r : trials_) if (r.source == mime || r.mime == mime) {
                ++total;
                if (r.pid > 0) ++launched;
            }
            if (total) label += " · " + tr("Samples launched: ") + std::to_string(launched) + "/" + std::to_string(total);
            if (auto it = repairs_.find(mime); it != repairs_.end()) {
                const auto &issue = it->second;
                auto before = stored_label(issue) + " (" + issue_reason(issue.issue) + "; " + tr("Opens with: ") +
                    (issue.effective.empty() ? tr("No compatible application installed") : issue.effective) + ")";
                add(Repairs, label, before, id.empty() ? tr("Inherited") : id + ".desktop");
                continue;
            }
            std::string old;
            if (!app_base_.at(mime).stored_default(old)) old = tr("Multiple or invalid defaults");
            auto source = imported_apps_.find(mime);
            if (source != imported_apps_.end() && !source->second.preset_name.empty())
                label += " • " + source->second.preset_name;
            add(Apps, label, old.empty() ? tr("Inherited") : old, id.empty() ? tr("Inherited") : id);
        }
        if (bookmark_draft_) {
            const auto &plan = bookmark_draft_->plan;
            auto after_places = plan.result();
            const auto &before_places = plan.base.entries;
            for (size_t i = 0; i < std::max(before_places.size(), after_places.size()); ++i) {
                if (i < before_places.size() && i < after_places.size() && before_places[i] == after_places[i]) continue;
                add(DirectoryPlaces, tr(plan.replace ? "Replace bookmarks" : "Merge bookmarks") + " #" + std::to_string(i + 1),
                    i < before_places.size() ? before_places[i].path : "—", i < after_places.size() ? after_places[i].path : "—");
            }
        }
        for (auto app : Searches::apps) if (catalogs_[app].draft) {
            const auto &edit = *catalogs_[app].draft;
            auto section = catalog_section(app);
            if (edit.full) {
                add(section, tr("Restore entire catalog"), std::to_string(edit.base.files.size() + edit.base.terminal.size()),
                    std::to_string(edit.rows.size()));
                auto removed = [&](const std::string &name) {
                    if (std::none_of(edit.rows.begin(), edit.rows.end(), [&](const auto &r) { return name == r.name; }))
                        add(section, name, local_search(edit, name), "—");
                };
                for (const auto &[name, d] : edit.base.files) removed(name);
                for (const auto &e : edit.base.terminal) removed(e.name);
            }
            for (const auto &r : edit.rows) if (r.selected)
                add(section, r.name, local_search(edit, r.name), app == Searches::Files ?
                    r.mapped.path + " · " + describe(r.file) : describe(r.terminal));
        }
        if (search_draft_) {
            const auto &edit = search_draft_->edit;
            if (!edit.scope.empty()) add(LauncherSection, tr("Default launcher scope"), tr(edit.base.scope), tr(edit.scope));
            if (!edit.content.empty()) {
                Launcher::Catalog::List next;
                Launcher::Catalog::decode(edit.content, next);
                const auto &before = edit.base.entries;
                for (size_t i = 0; i < std::max(next.size(), before.size()); ++i) {
                    if (i < next.size() && i < before.size() && next[i].revision == before[i].revision) continue;
                    auto label = [](const auto &e) { return e.name + " · " + e.query + " · " + e.location; };
                    add(LauncherSection, "#" + std::to_string(i + 1), i < before.size() ? label(before[i]) : "—",
                        i < next.size() ? label(next[i]) : "—");
                }
            }
        }
        if (clip_draft_) {
            const auto &from = clip_draft_->base.entries, &to = clip_draft_->desired;
            auto label = [](const Clips::Entry &e) { return e.name + " · " + std::to_string(e.text.size()) + " B"; };
            for (size_t i = 0; i < std::max(from.size(), to.size()); ++i) {
                if (i < from.size() && i < to.size() && from[i] == to[i]) continue;
                add(SnippetSection, "#" + std::to_string(i + 1), i < from.size() ? label(from[i]) : "—",
                    i < to.size() ? label(to[i]) : "—");
            }
        }
        if (editor_draft_) add(Editor, "SzpontEdit", editor_label(editor_draft_->base.values), editor_label(editor_draft_->desired));
        if (viewer_draft_) add(Viewer, "SzpontView", viewer_label(viewer_draft_->base.values), viewer_label(viewer_draft_->desired));
        for (const auto &[id, target] : rule_edit_.changes)
            add(Assignments, id, rule_label(Rules::get(rule_edit_.base.values, id)), rule_label(target));
        if (workspace_draft_) {
            const auto &edit = *workspace_draft_;
            for (unsigned i = 0; i <= Desks::count; ++i)
                if (edit.base.differs(edit.desired, i))
                    add(Workspaces, workspace_label(i), edit.base.values().field(i), edit.desired.field(i));
        }
        if (emulator_draft_) {
            const auto &records = emulator_base_.records;
            add(Apps, tr("Default terminal"), records.empty() ? tr("System default") : records.back(),
                emulator_draft_->empty() ? tr("System default") : *emulator_draft_);
        }
        auto fields = config_fields();
        for (int file = 0; file < FileCount; ++file) {
            if (file == LoginFile ? !login_dirty_ : file != DirsFile && !sys_dirty_) continue;
            for (auto &[key, value] : fields[file]) {
                auto old = config_base_[file].displayed(key);
                if (old != value) add(file == DirsFile ? Folders : file == LoginFile ? Login : Services,
                                      tr(field_names[key]), old, value);
            }
        }
        if (cards.empty()) page->add_card(std::make_shared<SectionCard>("No pending changes.", ""));
    }

    void refresh_review() {
        if (active_tab_ != review_tab_) return;
        auto previous = selected_sections();
        select_tab(review_tab_);
        for (auto &[section, toggle] : review_switches_) toggle->set_checked(previous & section, false);
    }

    void discard_recovery(unsigned mask) {
        auto fields = current_preset().fields();
        for (auto it = imported_fields_.begin(); it != imported_fields_.end();) {
            if (it->second.recovery && (mask & field_section(fields[it->first]))) it = imported_fields_.erase(it);
            else ++it;
        }
    }

    void revert_selected() {
        unsigned mask = selected_sections();
        if (!mask) return set_status(tr("Select a changed section."), true);
        for (auto section : import_sections) if (mask & section) review_imports_.erase(section);
        if (mask & Look) {
            pending_app_ = displayed_app_;
            imported_pins_ = {};
            local_pins_.reset();
            sync_appearance();
        }
        if (mask & Term) {
            terminal_.load(saved_terminal_);
            preview_terminal();
        }
        discard_recovery(mask);
        copy_sections(pending_region_, saved_region_, mask);
        if (mask & Region) sync_region();
        if (mask & (Input | Screen)) sync_display_input();
        if (mask & Screen) {
            imported_screen_.reset();
            mode_key_.clear();
            refresh_modes();
        }
        if (mask & Startup) {
            startup_drafts_.clear();
            imported_startup_.clear();
            startup_choices_.clear();
            show_startup_list();
        }
        if (mask & (Apps | Repairs)) {
            for (const auto &mime : XdgRegistry::document_types())
                if (mask & (repairs_.count(mime) ? Repairs : Apps)) discard_app(mime);
            if (mask & Apps) { emulator_draft_.reset(); imported_emulator_.reset(); }
            show_apps();
            show_emulators();
        }
        if (mask & Folders) sync_configs(DirsFile, DirsFile);
        if (mask & Editor) editor_draft_.reset();
        if (mask & LauncherSection) { search_draft_.reset(); read_queries(std::move(backup_queries_)); }
        for (auto app : Searches::apps) if (mask & catalog_section(app)) reset_catalog(app);
        if (mask & SnippetSection) { clip_draft_.reset(); read_clips(std::move(clips_.incoming)); }
        if (mask & DirectoryPlaces) { bookmark_draft_.reset(); read_bookmarks(); }
        if (mask & Viewer) viewer_draft_.reset();
        if (mask & Workspaces) workspace_draft_.reset();
        if (mask & ShortcutSection) { shortcut_draft_.reset(); read_shortcuts(); }
        if (mask & Assignments) rule_edit_ = {};
        if (mask & Services) {
            sync_configs(HostFile, ServicesFile);
            sys_dirty_ = false;
        }
        if (mask & Login) {
            sync_configs(LoginFile, LoginFile);
            login_dirty_ = false;
        }
        refresh_review();
        set_status(tr("Changes reverted."));
    }

    void revert_changes() {
        if (pending_mode_ || saving_) return;
        if (active_tab_ == review_tab_) return revert_selected();
        if (active_tab_ == presets_tab_) {
            review_imports_.clear();
            imported_fields_.clear();
            for (const auto &[id, source] : rule_edit_.sources) rule_edit_.changes.erase(id);
            rule_edit_.sources.clear();
            bookmark_draft_.reset();
            search_draft_.reset();
            for (auto app : Searches::apps) reset_catalog(app);
            read_queries(std::move(backup_queries_));
            clip_draft_.reset();
            read_clips(std::move(clips_.incoming));
            read_bookmarks();
            viewer_draft_.reset();
            editor_draft_.reset();
            workspace_draft_.reset();
            if (imported_emulator_) { emulator_draft_.reset(); imported_emulator_.reset(); show_emulators(); }
            for (const auto &[i, item] : imported_dirs_)
                if (dir_boxes_[i]->text() == item.target.value)
                    dir_boxes_[i]->set_text(config_base_[DirsFile].displayed(DocumentsDir + i));
            imported_dirs_.clear();
            dirs_page_->update();
            for (const auto &mime : XdgRegistry::document_types())
                if (imported_apps_.count(mime)) discard_app(mime);
            for (const auto &item : imported_startup_) startup_drafts_.erase(item.first);
            imported_startup_.clear();
            show_startup_list();
            pending_region_ = saved_region_;
            sync_region();
            sync_display_input();
            reload_terminal();
            load_appearance(ThemeManager::instance().read_appearance());
            sync_appearance();
            preview_preset();
            set_status(tr("Changes reverted."));
            return;
        }
        if (active_tab_ == apps_tab_ && editing_emulator_) return discard_emulator();
        if (active_tab_ == desktop_tab_) { rule_edit_ = {}; refresh_rules(); shortcut_draft_.reset(); read_shortcuts(); }
        if (active_tab_ == startup_tab_ || active_tab_ == apps_tab_) return refresh_catalog(true);
        if (catalog_pending_ && catalog_view_ == CatalogView::Defaults) invalidate_catalog();
        if (active_tab_ == terminal_tab_) {
            reload_terminal();
            set_status(tr("Terminal settings reloaded."));
            return;
        }
        if (active_tab_ == region_tab_) {
            discard_recovery(Region);
            reset_region(saved_region_);
            sync_region();
        } else if (active_tab_ == display_tab_) {
            discard_recovery(Input | Screen);
            imported_screen_.reset();
            mode_key_.clear();
            refresh_modes();
            pending_region_.input = saved_region_.input;
            pending_region_.dpms_minutes = saved_region_.dpms_minutes;
            sync_display_input();
            if (!reload_configs(LoginFile, LoginFile)) return;
            login_dirty_ = false;
        } else if (active_tab_ == dirs_tab_) {
            reload_dirs();
            return;
        } else if (active_tab_ == network_tab_) {
            if (!reload_configs(HostFile, ServicesFile)) return;
            sys_dirty_ = false;
        } else {
            load_appearance(ThemeManager::instance().read_appearance());
            sync_appearance();
        }
        update(header_rect_);
        set_status(tr("Changes reverted."));
    }

    using ConfigState = std::array<ConfigBase, FileCount>;
    ConfigState config_base_;
    struct ConfigChange {
        int file;
        FileSnapshot before;
        std::string content;
    };
    struct ConfigConflict {
        int key;
        std::string local;
        FieldValue external;
        bool keep{};
    };
    std::optional<ConfigConflict> config_conflict_;
    std::map<int, ConfigConflict> config_choices_;

    using StartupEntry = XdgRegistry::AutostartEntry;
    struct StartupConflict {
        std::string id;
        StartupPreference local;
        std::optional<StartupEntry> external;
        bool keep{};
    };
    using StartupChoices = std::map<std::string, StartupConflict>;
    StartupChoices startup_choices_;

    static const SzpontDesktop::XdgApp &startup_program(const StartupEntry &entry) {
        // A Hidden-only account mask inherits its command from the system file.
        return entry.app.hidden && entry.app.exec.empty() ? entry.system : entry.app;
    }

    static bool same_program(const SzpontDesktop::XdgApp &a, const SzpontDesktop::XdgApp &b,
                             bool translated = false) {
        return a.id == b.id && (translated || a.name == b.name) && a.exec == b.exec && a.try_exec == b.try_exec &&
               a.path == b.path && a.terminal == b.terminal && a.icon == b.icon;
    }

    static bool same_startup(const StartupEntry &a, const StartupEntry &b, bool translated = false) {
        return a.preference() == b.preference() && a.default_schedule == b.default_schedule &&
               a.user == b.user && a.editable == b.editable && a.default_enabled == b.default_enabled &&
               a.skip_reason == b.skip_reason && a.app.desktop_file == b.app.desktop_file &&
               a.system.desktop_file == b.system.desktop_file && a.system.hidden == b.system.hidden &&
               same_program(a.app, b.app, translated) && same_program(a.system, b.system, translated);
    }

    static const StartupEntry *find_startup(const std::vector<StartupEntry> &entries, const std::string &id) {
        for (const auto &entry : entries) if (entry.app.id == id) return &entry;
        return nullptr;
    }

    void sync_configs(int first, int last) {
        if (first == DirsFile) {
            imported_dirs_.clear();
            for (int key = DocumentsDir; key < FieldCount; ++key)
                dir_boxes_[key - DocumentsDir]->set_text(config_base_[DirsFile].displayed(key));
            dirs_page_->update();
        }
        if (first == HostFile) {
            hostname_box_->set_text(config_base_[HostFile].displayed(Host));
            dns1_box_->set_text(config_base_[ResolverFile].displayed(Primary));
            dns2_box_->set_text(config_base_[ResolverFile].displayed(Secondary));
            const auto &services = config_base_[ServicesFile];
            svc_net_switch_->set_checked(services.displayed(Network) == "true", false);
            svc_httpd_switch_->set_checked(services.displayed(Httpd) == "true", false);
            svc_sshd_switch_->set_checked(services.displayed(Sshd) == "true", false);
        }
        if (last == LoginFile) {
            const auto &login = config_base_[LoginFile];
            login_title_box_->set_text(login.displayed(Title));
            login_user_box_->set_text(login.displayed(Username));
            login_root_switch_->set_checked(login.displayed(AllowRoot) == "true", false);
        }
    }

    bool reload_configs(int first, int last) {
        auto loaded = config_base_;
        std::string failed;
        for (int file = first; file <= last; ++file) {
            FileSnapshot snap;
            loaded[file] = {};
            std::string path = config_paths[file];
            if (snap.capture(path))
                loaded[file] = ConfigDocument(file, snap.data, snap.base);
            if (!loaded[file].readable) failed = path;
        }
        if (!failed.empty()) {
            set_status(tr("Cannot load ") + failed + tr(". Retry Revert."), true);
            if (sys_dirty_ || login_dirty_) return false;
        }
        config_base_ = std::move(loaded);
        sync_configs(first, last);
        return failed.empty();
    }

    // A batch may still be rejected by the WM after rename. Keep the lock
    // until the last undo has run, but never while asking for a decision.
    struct ProfileLock {
        int fd{-1};
        void release() {
            if (fd >= 0) close(fd);
            fd = -1;
        }
        ~ProfileLock() { release(); }
    };

    struct Transaction {
        // Frozen on the X11 thread. No widgets, manager instances or UI callbacks.
        struct Draft {
            uint64_t generation;
            std::string mode, display_record;
            ConfigState config_base_;
            ConfigFields fields;
            std::map<int, ConfigConflict> config_choices_;
            bool sys_dirty_, login_dirty_, session, terminal, appearance;
            unsigned sections;
            session_settings_t saved_region_, pending_region_, form_region;
            TerminalProfile terminal_draft, saved_terminal_;
            Appearance appearance_draft, saved_app_;
            std::optional<WallpaperSource> wallpaper;
            XdgRegistry::Choices apps;
            XdgRegistry::Versions versions;
            std::string desktop_path;
            TerminalChoice emulator_base;
            std::optional<std::string> emulator;
            std::vector<XdgRegistry::AutostartEntry> startup;
            std::map<std::string, StartupPreference> startup_drafts;
            StartupChoices startup_choices;
            std::string dirs_path, selector_base;
            std::vector<ImportField> imports;
            AssociationIssues repairs;
            std::vector<FolderImport> folders;
            StartupImports startup_imports;
            SettingsPins::Guard pins;
            std::vector<DisplayMode> displays{};
            std::optional<ViewerImport> viewer{};
            std::optional<file_version_t> display_base{};
            std::optional<EditorImport> editor{};
            std::optional<ClipImport> snippets{};
            std::optional<Launcher::Edit> searches{};
            std::array<std::optional<Searches::Edit>, Searches::Count> catalogs{};
            bool has_catalogs() const { return catalogs[0] || catalogs[1]; }
            std::optional<WorkspaceImport> workspaces{};
            std::optional<BookmarkImport> bookmarks{};
            std::optional<RuleEdit> rules{};
            bool imports_mime{};
            bool reapply_display{};
            LiveAction input_action{LiveAction::None};
            file_version_t input_version{};
            std::string input_prompt{};
            std::map<std::string, Trial::Approval> tested_handlers{};
            Trial::Batch samples{};
            std::optional<RegionalProfiles::Selection> regional{};
            std::optional<SettingsDraft::Shortcuts> shortcuts{};
            std::optional<EffectiveSession::Recovery> active_restore{};
        };
        const Draft draft;
        explicit Transaction(Draft d) : draft(std::move(d)) {}
        ProfileLock session_lock_, system_lock_;
        SettingsJournal journal;
        SettingsHistory::Store history;
        MimeHistory::Journal mime_history;
        bool mime_published{}, mime_rolled_back{}, mime_warning{};
        std::unique_ptr<ViewerTransfer::Lock> viewer_lock;
        file_version_t viewer_directory{};
        bool history_warning{};
        bool editor_failed{}, editor_unsynced{};
        bool bookmarks_failed{}, bookmarks_unsynced{};
        bool workspace_failed{}, workspace_unsynced{};
        bool rules_failed{}, rules_unsynced{};
        std::map<std::string, file_version_t> history_versions;
        SettingsPresets::Draft prior;

        bool needs_history() const {
            return draft.shortcuts || draft.has_catalogs() || draft.searches || draft.session || draft.appearance || draft.terminal || draft.emulator || draft.viewer || draft.editor || draft.workspaces || draft.bookmarks || draft.rules || !draft.mode.empty() ||
                   !draft.apps.empty() || !draft.startup_drafts.empty();
        }

        // TerminalProfiles::read takes the shared coordinator lock. Read it
        // before begin(), then validate the token under the exclusive lock.
        bool read_terminal() {
            if (!needs_history()) return true;
            auto path = ProfileIO::profile_directory() + "/terminal.conf";
            ProfileRead state;
            if (!session_probe_name(path.c_str(), &history_versions[path])) {
                prior.term = TerminalProfiles::instance().read(&state);
                if (state == ProfileRead::Loaded || state == ProfileRead::Missing) return true;
            }
            save_error_ = tr(profile_changed);
            return false;
        }

        bool stable_history() {
            for (const auto &[path, version] : history_versions) {
                if (!settings_matches(path.c_str(), &version)) {
                    save_error_ = tr(profile_changed);
                    return false;
                }
            }
            return true;
        }

        bool stage_history() {
            if (!needs_history()) return true;
            save_error_ = tr("Cannot create a verified restore point. Settings not saved.");
            for (auto index : {0, 2, 3, int(SETTINGS_DESKTOP)}) {
                const auto &path = journal.path(index);
                if (session_probe_name(path.c_str(), &history_versions[path])) return false;
            }
            if (!stable_history()) return false;
            prior.session = session_settings(1);
            if (session_read_profile(getenv("HOME"), &prior.session) && errno != ENOENT) return false;
            ProfileRead state;
            prior.look = ThemeManager::snapshot_appearance(state);
            if (state != ProfileRead::Missing && state != ProfileRead::Loaded) return false;
            load_desktop_defaults(prior.look);
            normalize_appearance(prior.look);
            SettingsHistory::Local local;
            local.shell = prior.term.shell;
            std::string image;
            if (!SettingsTransfer::artwork(prior.look.wallpaper)) {
                // Managed imports are retired after a wallpaper change. Keep
                // their bytes; ordinary user files retain their exact path.
                if (prior.look.wallpaper.rfind(wallpaper_directory() + "/import-", 0) == 0) {
                    WallpaperSource source;
                    source.path = prior.look.wallpaper;
                    if (!source.inspect() || !source.matches(&image, &cancelled)) return false;
                } else local.wallpaper = prior.look.wallpaper;
            }
            FileSnapshot desktop;
            TerminalChoice emulator;
            if (!desktop.capture(journal.path(SETTINGS_DESKTOP), TerminalChoice::limit) ||
                (desktop.base.filesystem && (desktop.original.st_uid != geteuid() || (desktop.original.st_mode & 0022))) ||
                !emulator.parse(desktop.data)) return false;
            if (!emulator.records.empty() && TerminalChoice::available(emulator.records.back()))
                local.emulator = emulator.records.back();

            XdgRegistry::Choices apps;
            // Broken defaults must remain repairable. Never turn an invalid
            // record into an instruction to delete the repaired association.
            for (const auto &mime : XdgRegistry::document_types()) {
                XdgRegistry::Version version;
                std::string id;
                if (cancelled || XdgRegistry::read_version(mime, version)) return false;
                if (version.stored_default(id) && SettingsTransfer::Mime::parse_id(id)) apps.emplace(mime, id);
            }
            SettingsTransfer::Startup::Choices startup;
            if (!SettingsTransfer::Startup::capture(startup)) return false;
            auto screen = SettingsTransfer::Screen::capture(draft.displays);
            ViewerTransfer::Section viewer;
            if (draft.viewer) viewer = draft.viewer->base.values;
            Desks::Snapshot captured;
            const auto *snapshot = draft.workspaces ? &draft.workspaces->base : captured.capture() ? &captured : nullptr;
            if (snapshot && !snapshot->matches()) {
                save_error_ = tr(workspace_error);
                return false;
            }
            Desks::Section workspaces;
            if (snapshot) workspaces = snapshot->values();
            EditorTransfer::Section editor;
            EditorTransfer::Snapshot saved_editor;
            if (draft.editor) editor = draft.editor->base.values;
            else if (EditorTransfer::capture(saved_editor) && saved_editor.file.base.filesystem)
                editor = saved_editor.values;
            Places::Snapshot saved_places;
            Places::Section bookmarks;
            auto map = bookmark_mapping(journal.path(SETTINGS_DIRS), journal.path(SETTINGS_XDG));
            auto places = draft.bookmarks ? &draft.bookmarks->plan.base : saved_places.capture() ? &saved_places : nullptr;
            if (draft.bookmarks && !draft.bookmarks->plan.matches(map)) {
                save_error_ = tr(bookmark_error);
                return false;
            }
            if (places && !places->export_to(map, bookmarks)) {
                if (draft.bookmarks) return false;
                places = nullptr;
                bookmarks.reset();
            }
            RuleSection rules;
            PlacementStore::RuleSnapshot saved_rules;
            if (PlacementStore::read_rules(saved_rules)) rules = saved_rules.values;
            if (draft.rules && (!rules || !draft.rules->matches(saved_rules))) {
                save_error_ = tr(rule_error);
                return false;
            }
            // Restore points are created automatically. Only the explicit
            // export includes clipboard text; in-flight rollback uses the journal.
            Launcher::Section searches;
            if (draft.searches && !draft.searches->base.export_to(searches)) return false;
            Searches::Sections catalogs;
            for (auto app : Searches::apps) if (draft.catalogs[app] && !draft.catalogs[app]->base.export_to(app, catalogs)) return false;
            Bindings::Snapshot key_snapshot;
            Bindings::Section keys;
            if (draft.shortcuts) key_snapshot = draft.shortcuts->base;
            if (draft.shortcuts || key_snapshot.capture()) {
                keys = key_snapshot.profile;
                history_versions[key_snapshot.path] = key_snapshot.version;
            }
            Sets::Snapshot set_snapshot;
            Sets::Section sets;
            if (set_snapshot.capture() && set_snapshot.profile.version.filesystem) {
                sets = set_snapshot.profile;
                history_versions[set_snapshot.owner.path()] = set_snapshot.profile.version;
            }
            Regions::Snapshot regional;
            Regions::Section library;
            if (regional.capture() && !regional.profiles.empty()) {
                library = regional.profiles;
                history_versions[regional.root] = regional.directory;
                for (auto &[name, file] : regional.files) history_versions[file.path] = file.base;
            }
            Named::Snapshot presets;
            Named::Section named;
            if (presets.capture() && !presets.profiles.empty()) {
                named = std::move(presets.profiles);
                history_versions[presets.root] = presets.directory;
                for (auto &[name, file] : presets.files) history_versions[file.path] = file.base;
            }
            DocPins::Snapshot pins;
            DocPins::Section documents;
            if (pins.capture()) {
                documents = pins.portable();
                history_versions[pins.path] = pins.version;
            }
            Calc::Snapshot formats;
            Calc::Section calc;
            if (formats.capture()) {
                calc = {formats.values, Calc::all};
                history_versions[formats.path] = formats.version;
            }
            auto data = SettingsTransfer::encode(prior, apps, screen, {}, image, startup, false, viewer, workspaces, editor, bookmarks, rules, {}, searches, catalogs, keys, sets, library, named, documents, calc);
            std::string().swap(image);
            SettingsPresets::Draft checked;
            if (cancelled || SettingsTransfer::decode(data, prior, checked) ||
                !history.stage(local, data, snapshot, places, draft.searches ? &draft.searches->base : nullptr,
                               keys ? &key_snapshot : nullptr, sets ? &set_snapshot : nullptr, library ? &regional : nullptr,
                               nullptr, documents ? &pins : nullptr) ||
                !stable_history()) return false;
            save_error_.clear();
            return true;
        }
        ConfigState config_pending_;
        DirDefaults pending_defaults_;
        std::optional<ConfigConflict> config_conflict_;
        session_choices_t session_choices_{};
        unsigned session_conflicts_{};
        session_settings_t merged_region_{}, old_region_{};
        std::optional<session_settings_t> external_region;
        TerminalMerge terminal_merge_;
        AppearanceMerge appearance_merge_;
        TerminalProfile published_terminal;
        Appearance published_app, effective_app;
        std::string save_error_, app_conflict_;
        XdgRegistry::Version conflict_version_;
        std::vector<std::pair<std::string, file_version_t>> profiles;
        std::vector<ConfigChange> config_changes_;
        std::vector<std::function<bool()>> undo_;
        std::optional<StartupConflict> startup_conflict;
        bool conflict_startup(const std::string &id) {
            startup_conflict = StartupConflict{id, draft.startup_drafts.at(id), std::nullopt};
            save_error_ = tr("Startup ") + id + tr(" changed elsewhere.");
            return false;
        }

        enum class StartupPass { Check, Write, Verify };
        bool save_startup(StartupPass pass) {
            if (draft.startup_drafts.empty()) return true;
            // The UI may have exported a new LANG between the two verification
            // passes. XDG resolves localized names again on every scan.
            bool translated = phase == Phase::Committing && draft.session &&
                              (session_difference(&draft.saved_region_, &merged_region_) & SESSION_LANG);
            SettingsCatalog::Startup entries;
            if (int error = SettingsCatalog::read_startup(entries)) {
                save_error_ = tr("Read failed: ") + tr(strerror(error));
                return false;
            }
            XdgRegistry::ScheduleEdits schedules;
            std::vector<std::pair<const StartupEntry *, bool>> switches;
            for (const auto &[id, local] : draft.startup_drafts) {
                if (cancelled) return false;
                auto current = find_startup(entries, id);
                auto base = find_startup(draft.startup, id);
                // An imported choice was reviewed against a specific local
                // entry. Never accept a concurrent change as already applied.
                if (pass != StartupPass::Verify && draft.startup_imports.count(id) &&
                    (!current || !base || !base->same_profile(*current) || !same_startup(*base, *current)))
                    return conflict_startup(id);
                auto reviewed = draft.startup_choices.find(id);
                if (reviewed != draft.startup_choices.end()) {
                    const auto &choice = reviewed->second;
                    base = choice.external ? &*choice.external : nullptr;
                    if (choice.local != local) return conflict_startup(id);
                    if (!choice.keep) {
                        if (bool(base) != bool(current) || (base && !same_startup(*base, *current, translated)))
                            return conflict_startup(id);
                        continue;
                    }
                }
                if (!base || !current) return conflict_startup(id);
                if (disable_only(*base)) {
                    if (local.enabled || !(local.schedule == base->schedule)) return conflict_startup(id);
                    if (pass == StartupPass::Verify) {
                        if (!current->user || !current->app.hidden || current->preference() != local ||
                            !same_program(base->app, base->user ? current->app : current->system, translated))
                            return conflict_startup(id);
                    } else {
                        if (!same_startup(*base, *current) || !base->same_profile(*current)) return conflict_startup(id);
                        if (pass == StartupPass::Write) switches.emplace_back(base, false);
                    }
                    continue;
                }
                if (!current->editable) return conflict_startup(id);
                // Two windows may already agree. Adding/removing a mask changes
                // the source path, so compare the program that would actually run.
                if (current->preference() == local) {
                    if (!same_program(startup_program(*base), startup_program(*current), translated))
                        return conflict_startup(id);
                    continue;
                }
                if (pass == StartupPass::Verify || !same_startup(*base, *current))
                    return conflict_startup(id);
                if (!(base->schedule == local.schedule) && !base->same_profile(*current)) return conflict_startup(id);
                if (pass == StartupPass::Check) continue;

                // Use the reviewed version, not the scan's newer opaque file
                // tokens: even changes invisible in XdgApp must pass the CAS.
                if (!(base->schedule == local.schedule)) schedules.emplace_back(base, local.schedule);
                if (base->active() != local.enabled) switches.emplace_back(base, local.enabled);
            }
            if (switches.size() + !schedules.empty() > SETTINGS_STARTUP_MAX) {
                save_error_ = tr("Select at most 64 startup changes per Apply.");
                return false;
            }
            auto record = [&](const XdgRegistry::AutostartChange &change, const std::string *replacement) {
                if (cancelled) return int(ECANCELED);
                return journal.record_startup(change.path, change.sibling, change.parent,
                                              change.previous, change.staged, replacement);
            };
            auto fail = [&](const std::string &id, int error) {
                if (error == EAGAIN) return conflict_startup(id);
                save_error_ = tr("Startup ") + id + ": " + tr(strerror(error));
                return false;
            };
            if (int error = XdgRegistry::update_schedules(schedules, record))
                return fail(schedules.front().first->app.id, error);
            for (auto [entry, enabled] : switches) {
                if (int error = XdgRegistry::update_autostart(*entry, enabled, record))
                    return fail(entry->app.id, error);
            }
            return true;
        }

        bool save_emulator() {
            if (!draft.emulator) return true;
            FileSnapshot file;
            std::string content;
            if (!file.capture(draft.desktop_path, TerminalChoice::limit) ||
                (file.base.filesystem && (file.original.st_uid != geteuid() || (file.original.st_mode & 0022)))) {
                save_error_ = tr("Cannot read szpontdesktop.conf.");
                return false;
            }
            if (!reviewed_profile(file.path, file.base)) return false;
            if (!draft.emulator_base.update(file.data, *draft.emulator, content)) {
                save_error_ = tr("Terminal unavailable or settings changed. Discard the terminal choice and retry.");
                return false;
            }
            return publish_account_file(file, content, save_error_);
        }

        bool handlers_current() {
            for (const auto &sample : draft.samples) {
                if (auto problem = sample.stale(draft.emulator)) {
                    save_error_ = trial_text(sample.file.path) + ": " + tr(problem);
                    return false;
                }
            }
            for (const auto &[mime, approval] : draft.tested_handlers) {
                if (approval.current()) continue;
                save_error_ = mime + " (" + approval.id + ".desktop): " + tr(Trial::changed);
                return false;
            }
            return true;
        }

        bool save_apps() {
            if (draft.apps.empty()) return true;
            using UpdateStatus = XdgRegistry::UpdateStatus;
            // Use the registry's read-only repair path. Publish all edits once
            // through the journal hook, with the original per-MIME CAS tokens.
            for (const auto &[mime, expected] : draft.repairs) {
                XdgRegistry::Audit current;
                auto check = XdgRegistry::repair_defaults({mime}, draft.apps.at(mime), true, current);
                if (check.error || current.size() != 1 || current.front().issue != expected.issue ||
                    current.front().stored != expected.stored || current.front().effective != expected.effective) {
                    save_error_ = mime + ": " + tr("Repair out of date. Discard this type and review again.");
                    return false;
                }
            }
            if (mime_history.read_history()) {
                save_error_ = tr("Cannot read association history.");
                return false;
            }
            XdgRegistry::Audit audit;
            for (const auto &[mime, issue] : draft.repairs) audit.push_back(issue);
            auto action = draft.imports_mime ? "import" : audit.size() == draft.apps.size() ? "repair" :
                std::all_of(draft.apps.begin(), draft.apps.end(), [](const auto &p) { return p.second.empty(); })
                ? "reset" : "default";
            auto changes = MimeHistory::record(mime_history, action, draft.apps, draft.versions, &audit);
            if (changes.empty()) return true;
            FileSnapshot before;
            int history_error = 0;
            auto result = XdgRegistry::transact(changes, draft.versions,
                [&](const std::string &path, const file_version_t &staged) {
                    before.published = staged;
                    if (cancelled || !before.capture(path) || !reviewed_profile(path, before.base) || !journal.record(before))
                        return int(EIO);
                    history_error = mime_history.prepare(path, staged);
                    return history_error;
                }, [&] { return handlers_current() ? 0 : int(ECANCELED); });
            if (result.status == UpdateStatus::Failed && result.error == ECANCELED) {
                if (save_error_.empty()) save_error_ = tr(Trial::changed);
                return false;
            }
            if (history_error) {
                save_error_ = tr("Cannot save association history. Refresh and retry.");
                return false;
            }
            if (result.status == UpdateStatus::Conflict) {
                if (draft.repairs.count(result.mime)) {
                    save_error_ = result.mime + ": " + tr("Repair out of date. Discard this type and review again.");
                    return false;
                }
                app_conflict_ = result.mime;
                conflict_version_ = std::move(result.current);
                save_error_ = type_label(app_conflict_) + tr(" changed elsewhere.");
                return false;
            }
            if (result.status == UpdateStatus::Failed) {
                save_error_ = (result.mime.empty() ? tr("Default apps") : type_label(result.mime)) + ": " + tr(strerror(result.error));
                return false;
            }
            if (result.status == UpdateStatus::Unchanged) return true;
            mime_published = result.status != UpdateStatus::Indeterminate;
            bool synced = result.status == UpdateStatus::Published;
            if (!synced) save_error_ = tr(mime_published ? "Default apps sync failed." : "Association publication uncertain. Refresh before retrying.");
            profiles.emplace_back(before.path, before.published);
            undo_.push_back([this, file = std::move(before)] { return mime_rolled_back = file.restore(); });
            return synced;
        }

        bool merge_config(int file, std::string &error) {
            const auto &base = draft.config_base_[file];
            const auto &choices = draft.config_choices_;
            auto fields = draft.fields[file];
            for (auto it = fields.begin(); it != fields.end();) {
                auto &[key, value] = *it;
                if (value == base.displayed(key)) { it = fields.erase(it); continue; }
                if (file != DirsFile && value.find_first_of("\r\n") == std::string::npos) value = trim(value);
                if (!valid_config_field(key, value)) {
                    error = tr("Invalid ") + tr(field_names[key]) + ".";
                    return false;
                }
                if (file == DirsFile) value = dir_value(value);
                if (value == base.displayed(key)) it = fields.erase(it);
                else ++it;
            }
            FileSnapshot current;
            std::string path = file == DirsFile ? draft.dirs_path : config_paths[file];
            if (!base.readable || !current.capture(path, file == DirsFile ? 65536 : SETTINGS_MAX)) {
                if (fields.empty()) return true;
                error = tr("Cannot verify ") + path + tr(". Reload with Revert.");
                return false;
            }
            if (file == DirsFile) pending_defaults_ = dir_defaults();
            if (file == DirsFile && !draft.folders.empty() && !session_same_version(&base.version, &current.base)) {
                error = tr(profile_changed);
                return false;
            }
            ConfigDocument disk(file, current.data, current.base, pending_defaults_);
            if (!disk.readable) {
                if (fields.empty()) return true;
                error = tr("Invalid content in ") + current.path;
                return false;
            }
            bool unchanged = session_same_object(&base.version, &disk.version) && base.version.changes == disk.version.changes;
            std::map<int, std::string> edits;
            for (const auto &[key, local] : fields) {
                const auto &external = disk.values[key];
                if (external == local || (!external && local.empty())) continue;
                if ((!unchanged || file == DirsFile) && external != base.values[key]) {
                    auto choice = choices.find(key);
                    if (choice == choices.end() || choice->second.external != external || choice->second.local != local) {
                        config_conflict_ = ConfigConflict{key, local, external};
                        error = tr(field_names[key]) + tr(" changed elsewhere.");
                        return false;
                    }
                    if (!choice->second.keep) continue;
                }
                edits[key] = local;
            }
            config_pending_[file] = disk;
            if (edits.empty()) {
                if (file == DirsFile) profiles.emplace_back(path, current.base);
                return true;
            }
            auto content = disk.render(file, current.data, edits);
            if (content.size() > (file == DirsFile ? 65536u : unsigned(SETTINGS_MAX))) {
                error = current.path + tr(" is too large."); return false;
            }
            config_pending_[file] = ConfigDocument(file, content, {}, pending_defaults_);
            config_changes_.push_back({file, std::move(current), std::move(content)});
            return true;
        }

        std::unique_ptr<ProfileIO::ProfileFile> query_lock, scope_lock;
        std::array<std::unique_ptr<ProfileIO::ProfileFile>, Searches::Count> catalog_locks;
        bool save_catalogs() {
            for (auto app : Searches::apps) if (draft.catalogs[app]) {
                const auto &edit = *draft.catalogs[app];
                auto file = edit.base.file;
                auto &lock = catalog_locks[app];
                lock = std::make_unique<ProfileIO::ProfileFile>(Searches::profiles[app]);
                file_version_t parent{};
                if (file.path != journal.path(Searches::slots[app]) ||
                    !settings_config_root(getenv("HOME"), edit.base.root.c_str(), SETTINGS_CREATE) ||
                    lock->open_locked(true) != ProfileRead::Loaded || szpont_lversion(edit.base.root.c_str(), &parent) ||
                    !edit.base.matches() || !edit.current()) {
                    save_error_ = tr(Searches::changed);
                    return false;
                }
                if (!publish_account_file(file, edit.content, save_error_, &parent)) return false;
            }
            return true;
        }
        bool save_queries() {
            if (!draft.searches) return true;
            const auto &edit = *draft.searches;
            const auto &base = edit.base;
            save_error_ = tr(search_error);
            if (!settings_config_root(getenv("HOME"), base.root.c_str(), SETTINGS_CREATE)) return false;
            // Keep both launcher locks through account commit or guarded rollback.
            for (bool pref : {false, true}) {
                const auto &file = pref ? base.defaults : base.searches;
                if (file.path.empty()) continue;
                auto &lock = pref ? scope_lock : query_lock;
                lock = std::make_unique<ProfileIO::ProfileFile>(Launcher::profile(pref));
                if (file.path != journal.path(pref ? SETTINGS_SCOPE : SETTINGS_SEARCHES) ||
                    lock->open_locked(true) != ProfileRead::Loaded) return false;
            }
            file_version_t directory{};
            if (szpont_lversion(base.root.c_str(), &directory) || !base.matches() || !edit.current()) return false;
            for (bool pref : {false, true}) {
                auto file = pref ? base.defaults : base.searches;
                if (file.path.empty()) continue;
                if (!edit.current() || !publish_account_file(file, pref ? "scope=" + edit.scope + "\n" : edit.content,
                                                             save_error_, &directory)) return false;
            }
            save_error_.clear();
            return true;
        }

        bool save_snippets() {
            if (!draft.snippets) return true;
            const auto &edit = *draft.snippets;
            const auto &base = edit.base;
            auto path = base.path();
            ProfileIO::ProfileFile lock(Clips::Pins::profile_name());
            FileSnapshot file;
            file_version_t directory{};
            Clips::Section checked;
            auto content = Clips::Pins::encode(edit.desired);
            if (path != journal.path(SETTINGS_CLIPBOARD) || !base.matches() ||
                !settings_config_root(getenv("HOME"), base.directory.c_str(), SETTINGS_CREATE) ||
                lock.open_locked(true) != ProfileRead::Loaded || szpont_lversion(base.directory.c_str(), &directory) ||
                !file.capture(path, Clips::Pins::max_record) || !base.matches() ||
                !session_same_version(&file.base, &base.revision) || (file.base.filesystem &&
                (file.original.st_uid != geteuid() || (file.original.st_mode & 07077) || file.original.st_nlink != 1 ||
                 !Clips::Pins::decode_record(file.data, checked, geteuid()) || checked != base.entries)) ||
                !Clips::Pins::decode_record(content, checked, geteuid()) || checked != edit.desired) {
                save_error_ = tr(clip_error);
                return false;
            }
            return publish_account_file(file, content, save_error_, &directory);
        }

        bool save_viewer() {
            if (!draft.viewer) return true;
            const auto &base = draft.viewer->base;
            auto root = ProfileIO::profile_directory();
            auto path = ViewerTransfer::path();
            if (path != journal.path(SETTINGS_VIEWER) || !settings_config_root(getenv("HOME"), root.c_str(), SETTINGS_CREATE)) {
                save_error_ = tr(viewer_error);
                return false;
            }
            viewer_lock = std::make_unique<ViewerTransfer::Lock>(ViewerTransfer::Profile::name());
            FileSnapshot file;
            if (viewer_lock->open_locked(true) != ProfileRead::Loaded || szpont_lversion(root.c_str(), &viewer_directory) ||
                (base.directory.filesystem && !ViewerTransfer::Profile::same(base.directory, viewer_directory)) ||
                !ViewerTransfer::clean(viewer_directory) || !file.capture(path, sizeof(ViewerTransfer::Profile::Record)) ||
                !ViewerTransfer::Profile::exact(file.base, base.version) || (file.base.filesystem &&
                (file.original.st_uid != geteuid() || file.original.st_nlink != 1 || (file.original.st_mode & 0077) ||
                 file.data != ViewerTransfer::bytes(base.values)))) {
                save_error_ = tr(viewer_error);
                return false;
            }
            return publish_account_file(file, ViewerTransfer::bytes(draft.viewer->desired), save_error_, &viewer_directory);
        }

        bool publish_account_file(FileSnapshot &file, const std::string &content, std::string &error,
                                  const file_version_t *directory = nullptr) {
            if (cancelled || !journal.publish(file, content, directory)) {
                error = tr("Cannot publish ") + file.path + tr(". Retry Apply.");
                return false;
            }
            profiles.emplace_back(file.path, file.published);
            undo_.push_back([saved = file] { return saved.restore(); });
            if (settings_sync(file.path.c_str())) return true;
            error = tr("Cannot sync ") + file.path;
            return false;
        }

        bool save_configs(std::string &error, bool preview = false) {
            config_conflict_.reset();
            config_changes_.clear();
            config_pending_ = draft.config_base_;
            bool system = draft.sys_dirty_ || draft.login_dirty_;
            if (system && geteuid() != 0) { error = tr("Root privileges required to update /etc system files."); return false; }
            if (system && !preview) {
                system_lock_.fd = open("/etc", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (system_lock_.fd < 0 || flock(system_lock_.fd, LOCK_EX | LOCK_NB)) {
                    error = tr("Cannot lock /etc. Retry Apply.");
                    return false;
                }
            }
            bool ready = (!draft.sys_dirty_ || (merge_config(HostFile, error) && merge_config(ResolverFile, error) &&
                                                merge_config(ServicesFile, error))) &&
                         (!draft.login_dirty_ || merge_config(LoginFile, error));
            if (ready && (!draft.dirs_path.empty() || draft.emulator || draft.viewer || draft.searches || draft.has_catalogs())) {
                auto &path = draft.emulator || draft.viewer || draft.searches || draft.has_catalogs() ? draft.desktop_path : draft.dirs_path;
                auto root = path.substr(0, path.rfind('/'));
                if ((!draft.dirs_path.empty() && draft.dirs_path != journal.path(SETTINGS_DIRS)) ||
                    (draft.emulator && draft.desktop_path != journal.path(SETTINGS_DESKTOP)) ||
                    !settings_config_root(getenv("HOME"), root.c_str(), SETTINGS_CREATE)) {
                    error = tr("Cannot verify ") + path;
                    return false;
                }
                if (!draft.dirs_path.empty()) {
                    struct stat pending{};
                    auto path = expand_dir("$HOME/.xdg-user-dirs.move");
                    if (!lstat(path.c_str(), &pending) || errno != ENOENT) {
                        error = tr("Check folder move status first.");
                        return false;
                    }
                    if (!merge_config(DirsFile, error)) return false;
                }
                if (!preview) {
                    FileSnapshot selector;
                    if (!selector.capture(journal.path(SETTINGS_XDG), 220) ||
                        (selector.data != draft.selector_base && selector.data != root)) {
                        error = tr("Cannot verify ") + journal.path(SETTINGS_XDG);
                        return false;
                    }
                    for (const auto &folder : draft.folders) {
                        if (!session_same_version(&selector.base, &folder.selector)) {
                            error = tr(profile_changed);
                            return false;
                        }
                    }
                    if (selector.data != root && (selector.base.filesystem || root != std::string(getenv("HOME")) + "/.config")) {
                        if (!publish_account_file(selector, root, error)) return false;
                    } else profiles.emplace_back(selector.path, selector.base);
                }
            }
            if (!ready || preview) {
                config_changes_.clear();
                profiles.clear();
                return ready;
            }
            for (auto &change : config_changes_) {
                if (cancelled) return false;
                auto &file = change.before;
                if (change.file == DirsFile) {
                    if (!check_folders()) return false;
                    if (!publish_account_file(file, change.content, error)) return false;
                    config_pending_[DirsFile].version = file.published;
                    continue;
                }
                if (!replace_text(file.path, change.content, file.base.filesystem ? file.original.st_mode & 0777 : 0644,
                                  file.base, file.published)) {
                    error = tr("Cannot publish ") + file.path + tr(". Retry Apply.");
                    return false;
                }
                config_pending_[change.file].version = file.published;
                // The rename already took effect even if the directory sync fails.
                undo_.push_back([&file] { return file.restore(); });
                if (fsync(system_lock_.fd)) { error = tr("Cannot sync ") + file.path; return false; }
            }
            return true;
        }

        session_update_t session_update_{};
        std::optional<SzpontSession::ActiveProfile> activation_before;
        RegionalProfiles::UndoJournal region_history;

        bool prepare_session() {
            session_conflicts_ = 0;
            if (!draft.session) return true;
            const char *home = getenv("HOME");
            session_lock_.fd = session_lock_profile(home, LOCK_EX);
            if (session_lock_.fd < 0) {
                save_error_ = tr("Profile lock: ") + tr(strerror(errno));
                return false;
            }

            auto profile = session_settings(0);
            if (session_begin_profile(home, session_lock_.fd, &session_update_, &profile)) {
                save_error_ = tr("Cannot read profile: ") + tr(strerror(errno));
                session_lock_.release();
                return false;
            }
            if (!reviewed_profile(session_update_.path, session_update_.base)) return false;
            if (!session_update_.base.filesystem) profile = session_settings(1);
            if (draft.active_restore && (!draft.active_restore->matches(session_update_) ||
                session_difference(&draft.saved_region_, &profile))) {
                save_error_ = tr("Settings changed. Refresh and try again.");
                return false;
            }
            if (draft.regional && (!session_same_object(&draft.regional->parent, &session_update_.parent) ||
                !session_same_version(&draft.regional->version, &session_update_.base) ||
                session_difference(&draft.saved_region_, &profile))) {
                save_error_ = tr("Settings changed. Refresh and try again.");
                return false;
            }
            session_conflicts_ = session_merge_profile(&draft.saved_region_, &draft.pending_region_, &profile,
                                                       &session_choices_, &merged_region_);
            if (session_conflicts_) {
                session_lock_.release();
                save_error_ = tr("Session profile changed elsewhere. Draft not applied.");
                return false;
            }
            auto checked = merged_region_;
            if (!session_setting(&checked, "TZ", merged_region_.zone + 3)) {
                session_lock_.release();
                save_error_ = tr("Time zone unavailable");
                return false;
            }
            return true;
        }

        static std::string session_error(int state, int error, bool undo) {
            if (state == SESSION_CONFLICT)
                return tr(undo ? "Session rollback conflict. Current profile kept." : "Session profile changed during save.");
            if (state == SESSION_UNCERTAIN)
                return tr(undo ? "Cannot confirm session rollback. Check the journal with szpontsettings --status."
                               : "Cannot confirm session profile publication.");
            if (state == SESSION_UNSYNCED)
                return tr(undo ? "Session restored, but directory sync failed: " : "Profile sync: ") + tr(strerror(error));
            return tr(undo ? "Profile rollback: " : "Profile save: ") + tr(strerror(error));
        }

        bool save_session() {
            const auto &profile = merged_region_;
            old_region_ = session_settings(1);
            // Keep the journal until undo (including its own directory barrier)
            // is proven. A failed rename may already have consumed the staging name.
            undo_.push_back([this] {
                auto &u = session_update_;
                int state = session_rollback_profile(&u);
                if (state == SESSION_UNCERTAIN) state = session_rollback_profile(&u);
                if (state == SESSION_UNSYNCED) state = session_rollback_profile(&u);
                bool restored = state == SESSION_DURABLE;
                if (!restored) save_error_ += " " + session_error(state, errno, true);
                // Re-read under the lock: the baseline may itself include edits
                // merged from another session. Never activate a pending draft.
                session_update_t disk{};
                auto current = session_settings(0);
                if (session_begin_profile(u.home, u.dir, &disk, &current) ||
                    !session_same_object(&disk.parent, &u.parent)) {
                    if (restored) save_error_ += " " + session_error(SESSION_UNCERTAIN, errno, true);
                    return false;
                }
                if (session_same_version(&disk.base, &u.base)) {
                    if (disk.original_mode != u.original_mode || strcmp(disk.original, u.original)) {
                        save_error_ += " " + session_error(SESSION_CONFLICT, EAGAIN, true);
                        external_region = current;
                        return false;
                    }
                    if (session_difference(&current, &draft.saved_region_))
                        external_region = current;
                    return restored;
                }
                if (restored) save_error_ += " " + session_error(SESSION_CONFLICT, EAGAIN, true);
                if (!disk.base.filesystem || (!session_same_version(&disk.base, &u.published) &&
                                              !session_same_version(&disk.base, &u.staged)))
                    external_region = current;
                return false;
            });
            auto record = [](void *context, const file_version_t *staged) {
                auto &tx = *static_cast<Transaction *>(context);
                FileSnapshot file;
                file.published = *staged;
                const auto &u = tx.session_update_;
                if (tx.cancelled || !file.capture(u.path, sizeof(u.original) - 1)) return EIO;
                if (!session_same_version(&file.base, &u.base) || file.data != u.original ||
                    !session_matches(&u, &u.base)) return EAGAIN;
                for (const auto &field : tx.draft.imports)
                    if (field.recovery && !field.recovery->current()) return EAGAIN;
                if (!tx.journal.record(file)) return EIO;
                if (tx.draft.active_restore) {
                    // Staging and journaling can block and change the directory
                    // revision. Pin the new revision across the final X11 check.
                    file_version_t staged_parent{}, now{};
                    if (fversion(u.dir, &staged_parent) || !session_same_object(&u.parent, &staged_parent) ||
                        !tx.handoff(Phase::CheckDesktop) || fversion(u.dir, &now) ||
                        !session_same_version(&staged_parent, &now) || !session_matches(&u, &u.base)) return EIO;
                }
                return 0;
            };
            auto &u = session_update_;
            int state = session_commit_checked(&u, &profile, record, this);
            if (state == SESSION_UNCERTAIN) state = session_confirm_profile(&u);
            if (state == SESSION_UNSYNCED) state = session_confirm_profile(&u);
            if (state != SESSION_DURABLE) {
                save_error_ = session_error(state, errno, false);
                return false;
            }
            return true;
        }

        file_version_t imported{}, previous_profile{};
        bool importing() const { return draft.wallpaper && !draft.wallpaper->destination.empty(); }

        static bool private_folder(const std::string &dir, settings_root_mode mode) {
            struct stat st{};
            return !dir.empty() && settings_config_root(getenv("HOME"), dir.c_str(), mode) &&
                   !lstat(dir.c_str(), &st) && !(st.st_mode & 0077);
        }

        bool prepare_wallpaper() {
            const auto &source = *draft.wallpaper;
            const auto &path = source.destination;
            auto dir = wallpaper_directory();
            save_error_ = tr("Cannot prepare private wallpaper copy.");
            if (path.substr(0, path.rfind('/')) != dir || path.size() + 6 >= 256 ||
                !private_folder(dir, SETTINGS_CREATE)) return false;
            struct statfs space{};
            if (statfs(dir.c_str(), &space) || (space.f_flags & ST_RDONLY)) return false;
            uint64_t unit = space.f_frsize ? space.f_frsize : space.f_bsize;
            // The live system's unbounded ramfs reports no block pool.
            if (!space.f_blocks && space.f_type == 0x858458f6UL) {
                struct sysinfo memory{};
                if (sysinfo(&memory)) return false;
                unit = memory.mem_unit;
                space.f_blocks = memory.totalram;
                space.f_bavail = space.f_bfree = memory.freeram;
            }
            if (!unit || unit == UINT64_MAX || !space.f_blocks || space.f_blocks == UINT64_MAX ||
                space.f_bavail > space.f_bfree || space.f_bfree > space.f_blocks) {
                save_error_ = tr("Space counters unavailable");
                return false;
            }
            if (space.f_bavail < 1 + (uint64_t(source.selected.st_size) - 1) / unit) {
                save_error_ = tr("Not enough space for the wallpaper.");
                return false;
            }
            std::string bytes;
            if (!source.embedded && !source.matches(&bytes, &cancelled)) {
                save_error_ = tr("Wallpaper changed. Select it again.");
                return false;
            }
            // settings_replace uses a private sibling, fsync and a guarded
            // no-replace rename when the expected version is absent.
            const auto &content = source.embedded ? source.embedded->bytes : bytes;
            if (cancelled || !replace_text(path, content, 0600, {}, imported) || !settings_sync(path.c_str())) return false;
            if (source.embedded && source.embedded->desktop_preview) {
                // Check the published bytes, not just whether a decoder can
                // still open a truncated or otherwise altered PNG.
                int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
                if (fd < 0) return false;
                struct stat st{};
                bool exact = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == source.selected.st_size &&
                             st.st_uid == geteuid() && !(st.st_mode & 0077) &&
                             source.read_bytes(fd, bytes, &cancelled) && bytes == content;
                close(fd);
                if (!exact) return false;
            }
            std::string().swap(bytes);
            if (cancelled || !settings_matches(path.c_str(), &imported) || !load_artwork(path, {1, 1}, true) ||
                !settings_matches(path.c_str(), &imported)) return false;
            profiles.emplace_back(path, imported);
            save_error_.clear();
            return true;
        }

        // A path prefix alone is never evidence of ownership. Bind each
        // committed import to this profile and the exact, unmodified inode.
        static std::string receipt(const std::string &path, const file_version_t &v) {
            return ProfileIO::profile_directory() + "\n" + path + "\n" + std::to_string(v.filesystem) + ":" +
                   std::to_string(v.inode) + ":" + std::to_string(v.generation) + ":" + std::to_string(v.changes);
        }

        void finish_wallpaper() {
            if (journal.error || !restored || !draft.appearance) return;
            const auto &old = draft.saved_app_.wallpaper;
            auto dir = wallpaper_directory();
            const auto prefix = dir + "/import-";
            bool retire = committed && previous_profile.filesystem && old != published_app.wallpaper &&
                          old.find(prefix) == 0 && old.size() == prefix.size() + 32 + 4 &&
                          old.find_first_not_of("0123456789abcdef", prefix.size()) == prefix.size() + 32 &&
                          (old.substr(old.size() - 4) == ".jpg" || old.substr(old.size() - 4) == ".png");
            if (!imported.filesystem && !retire) return;
            if (!private_folder(dir, SETTINGS_EXISTING)) return;
            ProfileIO::ProfileFile profile("appearance");
            if (profile.open_locked(true) != ProfileRead::Loaded) return;
            ProfileIO::Entries entries;
            auto state = profile.snapshot([&](int fd, const std::string &) { return ProfileIO::read_ini(fd, entries); });
            if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return;
            const auto &current = entries["wallpaper"];
            if (committed && current != published_app.wallpaper) return;
            auto remove_unused = [&](const std::string &path, const file_version_t &v) {
                struct stat st{};
                if (current == path || lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
                    st.st_nlink != 1 || (st.st_mode & 0077)) return false;
                // A selected file or the live profile may name the same image through a link.
                struct stat other{};
                for (const auto *ref : {&current, draft.wallpaper ? &draft.wallpaper->path : &current}) {
                    if (ref->empty() || *ref == "auto") continue;
                    if (!stat(ref->c_str(), &other) && other.st_dev == st.st_dev && other.st_ino == st.st_ino) return false;
                }
                SettingsPresets::Store presets;
                return Named::open_store(presets, true) && !presets.retains(path, st) &&
                       !szpont_publish_file(path.c_str(), nullptr, 0, &v, nullptr);
            };
            if (imported.filesystem) {
                const auto &path = draft.wallpaper->destination;
                if (current != path) {
                    if (remove_unused(path, imported)) settings_sync(path.c_str());
                } else if (committed && settings_matches(path.c_str(), &imported)) {
                    file_version_t token{};
                    if (replace_text(path + ".owner", receipt(path, imported), 0600, {}, token)) settings_sync(path.c_str());
                }
            }
            if (!retire) return;
            FileSnapshot proof;
            file_version_t version{};
            if (szpont_lversion(old.c_str(), &version) || !proof.capture(old + ".owner", 1024) ||
                proof.original.st_uid != geteuid() || (proof.original.st_mode & 0077) ||
                proof.data != receipt(old, version) || !remove_unused(old, version)) return;
            szpont_publish_file(proof.path.c_str(), nullptr, 0, &proof.base, nullptr);
            settings_sync(old.c_str());
        }

        // Compare again under the writer's lock, against the exact version
        // used for publication rather than a fresh lookup of the pathname.
        bool reviewed_profile(const std::string &path, const file_version_t &base) {
            auto prior_version = history_versions.find(path);
            if (prior_version != history_versions.end() && !session_same_version(&prior_version->second, &base)) {
                save_error_ = tr(profile_changed);
                return false;
            }
            for (const auto &field : draft.imports) {
                if (field.profile.path == path && !field.shell_matches()) {
                    save_error_ = tr(shell_changed);
                    return false;
                }
                if (field.profile.path == path && !session_same_version(&field.profile.base, &base)) {
                    save_error_ = tr(profile_changed);
                    return false;
                }
            }
            return true;
        }

        std::string changed_pin;
        bool check_pins() {
            changed_pin = draft.pins.changed();
            if (changed_pin.empty()) return true;
            save_error_ = changed_pin + ": " + tr("Preview changed. Review the differences again.");
            return false;
        }

        bool save_ui_profile(bool terminal) {
            FileSnapshot before;
            auto capture = [&](const std::string &path, int staged) {
                if (cancelled || !before.capture(path) || fversion(staged, &before.published)) return false;
                if (!reviewed_profile(path, before.base)) return false;
                if (!terminal && !check_pins()) return false;
                if (!terminal && draft.wallpaper) {
                    if (!draft.wallpaper->matches(nullptr, &cancelled)) return false;
                    if (importing() && published_app.wallpaper == draft.wallpaper->destination &&
                        (!imported.filesystem || !settings_matches(published_app.wallpaper.c_str(), &imported))) return false;
                }
                if (!terminal && !session_same_version(&previous_profile, &before.base)) previous_profile = {};
                return !cancelled && journal.record(before);
            };
            auto result = terminal
                ? TerminalProfiles::publish(draft.terminal_draft, draft.saved_terminal_, save_error_, terminal_merge_,
                                            capture, published_terminal)
                : ThemeManager::publish_appearance(draft.appearance_draft, draft.saved_app_, appearance_merge_,
                                                   save_error_, capture, published_app);
            if (result != ProfileSave::Saved && result != ProfileSave::PublishedUnsynced) return false;
            profiles.emplace_back(before.path, before.published);
            // Use the directory of the snapshot, even if the environment changes.
            auto lock = before.path.substr(0, before.path.rfind('/')) + (terminal ? "/.terminal.lock" : "/.appearance.lock");
            undo_.push_back([file = std::move(before), lock] {
                int fd = open(lock.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
                if (fd < 0) return false;
                bool restored = !flock(fd, LOCK_EX | LOCK_NB) && file.restore();
                close(fd);
                return restored;
            });
            if (result == ProfileSave::PublishedUnsynced)
                save_error_ = terminal ? tr("Cannot sync terminal settings.") : tr("Cannot sync appearance settings.");
            return result == ProfileSave::Saved;
        }

        bool check_folders() {
            for (const auto &folder : draft.folders) {
                if (folder.target.matches()) continue;
                save_error_ = folder.target.value + ": " + tr(folder_error);
                return false;
            }
            return true;
        }

        bool check_imports(bool published) {
            if (!handlers_current()) return false;
            if (draft.regional && !draft.regional->undo && !draft.regional->source.matches(draft.regional->source.base)) {
                save_error_ = tr(SettingsPresets::io_error);
                return false;
            }
            for (const auto &edit : draft.catalogs) if (edit && ((!published && !edit->base.matches()) || !edit->current())) {
                save_error_ = tr(Searches::changed);
                return false;
            }
            if (draft.searches) {
                auto planned = draft.bookmarks ? draft.bookmarks->plan.result() : Places::DB::Bookmarks{};
                if ((!published && !draft.searches->base.matches()) ||
                    !draft.searches->current(draft.bookmarks ? &planned : nullptr)) {
                    save_error_ = tr(search_error);
                    return false;
                }
            }
            if (!published && draft.snippets && !draft.snippets->base.matches()) {
                save_error_ = tr(clip_error);
                return false;
            }
            if (draft.rules) {
                PlacementStore::RuleSnapshot now;
                if (!PlacementStore::read_rules(now) || !draft.rules->matches(now)) {
                    save_error_ = tr(rule_error);
                    return false;
                }
            }
            if (draft.editor && !draft.editor->base.matches()) {
                save_error_ = tr(editor_error);
                return false;
            }
            if (draft.workspaces && !draft.workspaces->base.matches()) {
                save_error_ = tr(workspace_error);
                return false;
            }
            if (draft.shortcuts) {
                if (!(keys_applied ? published_keys.matches() : draft.shortcuts->base.matches())) {
                    save_error_ = tr(keys_changed);
                    return false;
                }
                if (!draft.shortcuts->apps.changed().empty()) {
                    save_error_ = tr("Shortcut or application changed. Review and retry.");
                    return false;
                }
            }
            if (!check_pins() || !check_folders()) return false;
            for (const auto &[id, guard] : draft.startup_imports) {
                if (!guard.source.matches(guard.source.base)) {
                    save_error_ = tr(backup_changed);
                    return false;
                }
                if (!guard.entries_match(published)) return conflict_startup(id);
            }
            for (const auto &field : draft.imports) {
                // Recovery tracks the private source through publication. The
                // destination is merged per field by session_merge_profile.
                if (field.recovery) {
                    if (field.recovery->current()) continue;
                    save_error_ = tr(backup_changed);
                    return false;
                }
                if (field.shell && (!field.shell_matches() || (published && published_terminal.shell != field.shell->path))) {
                    save_error_ = tr(shell_changed);
                    return false;
                }
                if (!settings_matches(field.source.c_str(), &field.version)) {
                    save_error_ = field.preset_name.empty() ? tr(backup_changed) :
                        field.preset_name + ": " + tr(Named::changed);
                    return false;
                }
                if (!published && !field.profile.matches(field.profile.base)) {
                    save_error_ = field.preset_name.empty() ? tr(profile_changed) :
                        field.preset_name + ": " + tr(profile_changed);
                    return false;
                }
            }
            return true;
        }

        bool verify() {
            if (draft.viewer && !ViewerTransfer::clean(viewer_directory)) {
                save_error_ = tr(viewer_error);
                return false;
            }
            if (!history.ready()) { save_error_ = tr(SettingsHistory::unavailable); return false; }
            if (!check_imports(true)) return false;
            if (draft.emulator && !draft.emulator->empty() && !TerminalChoice::available(*draft.emulator)) {
                save_error_ = tr("Default terminal") + ": " + tr("Unavailable");
                return false;
            }
            if (!save_startup(StartupPass::Verify)) return false;
            std::string changed;
            if (!journal.verify_startup(changed)) {
                save_error_ = changed + tr(" changed during save.");
                return false;
            }
            for (const auto &change : config_changes_) {
                if (!change.before.matches(change.before.published)) {
                    save_error_ = change.before.path + tr(" changed during save.");
                    return false;
                }
            }
            for (const auto &[path, version] : profiles) {
                FileSnapshot file;
                file.path = path;
                if (!file.matches(version)) {
                    save_error_ = path + tr(" changed during save.");
                    return false;
                }
            }
            if (draft.session) {
                auto &u = session_update_;
                if (u.publication == SESSION_DURABLE) u.publication = session_check_profile(&u, &u.published);
                if (u.publication != SESSION_DURABLE) {
                    save_error_ = session_error(u.publication, errno, false);
                    return false;
                }
            }
            return true;
        }

        // The WM owns the trial and writes the display profile before our
        // final verification. Cover that last interval with a versioned undo.
        FileSnapshot display_before;
        bool mode_kept{}, display_restored{};

        bool track_display() {
            if (!mode_kept) return true;
            FileSnapshot live;
            if (!live.capture(display_before.path) || live.data.rfind(draft.display_record, 0) != 0) {
                save_error_ = tr("Conflict: display profile changed elsewhere.");
                restored = false;
                return false;
            }
            display_before.published = live.base;
            profiles.emplace_back(live.path, live.base);
            undo_.push_back([this] {
                ProfileLock lock;
                lock.fd = open(getenv("HOME"), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (lock.fd < 0 || flock(lock.fd, LOCK_EX | LOCK_NB)) return false;
                display_restored = session_same_version(&display_before.base, &display_before.published)
                    ? display_before.matches(display_before.base) : display_before.restore();
                return display_restored;
            });
            return true;
        }

        bool prepare() {
            if (!check_imports(false)) return false;
            if (!save_startup(StartupPass::Check)) return false;
            if (draft.wallpaper && !draft.wallpaper->matches()) {
                save_error_ = tr("Wallpaper changed. Select it again.");
                return false;
            }
            if (draft.appearance) {
                ProfileRead state;
                auto profile = ProfileIO::profile_directory() + "/appearance.conf";
                if (szpont_lversion(profile.c_str(), &previous_profile)) previous_profile = {};
                auto disk = ThemeManager::snapshot_appearance(state);
                if (disk.wallpaper != draft.saved_app_.wallpaper || !settings_matches(profile.c_str(), &previous_profile))
                    previous_profile = {};
                if (state == ProfileRead::Conflict || state == ProfileRead::Unreadable) {
                    save_error_ = tr("Cannot read appearance.conf.");
                    return false;
                }
                Appearance preview;
                if (!appearance_merge_.merge(draft.saved_app_, draft.appearance_draft, disk, preview)) {
                    save_error_ = tr("Appearance changed elsewhere.");
                    return false;
                }
                if (importing() && preview.wallpaper == draft.wallpaper->destination && !prepare_wallpaper()) return false;
            }
            if (draft.terminal && !TerminalProfiles::prepare_disk(draft.terminal_draft, draft.saved_terminal_,
                                                                  terminal_merge_, save_error_)) return false;
            if (!prepare_session()) return false;
            if (draft.session && !region_history.load(session_update_, RegionalProfiles::values(session_choices_.reviewed))) {
                save_error_ = tr("Cannot verify regional undo history.");
                return false;
            }
            session_lock_.release();
            if (draft.mode.empty()) return true;
            if (!display_before.capture(std::string(getenv("HOME")) + "/.szpontos-display")) {
                save_error_ = tr("Cannot save display profile.");
                return false;
            }
            if (draft.display_base && !session_same_version(&display_before.base, &*draft.display_base)) {
                save_error_ = tr("Conflict: display profile changed elsewhere.");
                return false;
            }
            return save_configs(save_error_, true);
        }

        bool publish(SettingsPresets::Store &regions) {
            if (!check_imports(false) || !stable_history()) return false;
            auto previewed = merged_region_;
            if (cancelled || !prepare_session()) return false;
            if (draft.session && !region_history.prepare(session_update_, RegionalProfiles::values(session_choices_.reviewed),
                                                         RegionalProfiles::values(merged_region_), draft.regional)) {
                save_error_ = tr("Settings changed. Refresh and try again.");
                return false;
            }
            // Acquire after the keyboard prompt, in profile → collection order.
            if (draft.regional && !draft.regional->verify(regions)) {
                save_error_ = tr(SettingsPresets::io_error);
                return false;
            }
            if (draft.session && (session_difference(&previewed, &merged_region_) & RegionalProfiles::keyboard)) {
                save_error_ = tr("Settings changed. Refresh and try again.");
                return false;
            }
            if (cancelled || !save_configs(save_error_) ||
                cancelled || !save_emulator() || !save_apps() || !save_startup(StartupPass::Write)) return false;
            if (cancelled || !save_catalogs() || !save_queries() || !save_snippets() || !save_viewer() || (draft.terminal && !save_ui_profile(true))) return false;
            if (cancelled || (draft.appearance && !save_ui_profile(false))) return false;
            if (draft.appearance) {
                effective_app = published_app;
                load_desktop_defaults(effective_app);
            }
            if (!draft.mode.empty() && !display_before.matches(display_before.base)) {
                save_error_ = tr("Conflict: display profile changed elsewhere.");
                return false;
            }
            // Recheck X11 on its owning thread while the worker holds the
            // exclusive profile lock, immediately before staging session.conf.
            if (draft.active_restore) {
                if (!handoff(Phase::CheckDesktop)) return false;
                file_version_t parent{};
                if (fversion(session_update_.dir, &parent) || !session_same_version(&parent, &draft.active_restore->directory)) {
                    save_error_ = tr("Settings changed. Refresh and try again.");
                    return false;
                }
            }
            return !cancelled && (!draft.session || save_session()) && verify();
        }

        // Only the worker touches the journal. At each handoff it parks without
        // holding the mailbox mutex, so a WM timeout can always cancel promptly.
        enum class Phase { Checking, Keyboard, Preview, Writing, CheckDesktop, Published, Committing, Shortcuts, RestoreKeys, Undoing, Done };
        Keys::Reply keys_reply{Keys::Reply::Failed};
        uint64_t keys_token{};
        Bindings::Snapshot published_keys, restored_keys;
        bool keys_applied{}, keys_restored{}, keys_uncertain{};
        std::atomic<Phase> phase{Phase::Checking};
        std::atomic<bool> cancelled{false};
        bool committed{}, restored{true};
        pthread_t worker{};
        pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
        pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
        bool started{};

        bool handoff(Phase ready) {
            pthread_mutex_lock(&mutex);
            phase = ready;
            while (!cancelled && phase == ready) pthread_cond_wait(&wake, &mutex);
            pthread_mutex_unlock(&mutex);
            return !cancelled;
        }

        void resume(Phase next) {
            pthread_mutex_lock(&mutex);
            if (next == Phase::Undoing) cancelled = true;
            else if (!cancelled && (((phase == Phase::Keyboard || phase == Phase::Preview || phase == Phase::CheckDesktop) && next == Phase::Writing) ||
                                    ((phase == Phase::Published || phase == Phase::Shortcuts || phase == Phase::RestoreKeys) &&
                                     next == Phase::Committing))) phase = next;
            pthread_cond_signal(&wake);
            pthread_mutex_unlock(&mutex);
        }

        // Only the WM can test X grabs and publish the account profile. A
        // matching reply alone is insufficient: verify both sides of the CAS.
        bool publish_keys(bool undo) {
            const auto &edit = *draft.shortcuts;
            const auto &from = undo ? published_keys : edit.base;
            const auto &to = undo ? edit.base.profile : edit.desired;
            auto &result = undo ? restored_keys : published_keys;
            if (!from.matches()) { save_error_ = tr(keys_changed); return false; }
            if (!handoff(undo ? Phase::RestoreKeys : Phase::Shortcuts)) return false;
            bool accepted = keys_reply == Keys::Reply::Saved || keys_reply == Keys::Reply::Unsynced;
            keys_uncertain = keys_reply == Keys::Reply::Waiting || keys_reply == Keys::Reply::Unsynced;
            if ((accepted || keys_reply == Keys::Reply::Waiting) && keys_token && result.capture() &&
                result.profile.revision == std::to_string(keys_token) && result.profile.base == from.profile.revision &&
                result.profile.keys == to.keys && result.profile.apps == to.apps) return true;
            save_error_ = tr(keys_reply == Keys::Reply::Busy ? "X11 shortcut unavailable. Previous bindings kept." :
                             keys_reply == Keys::Reply::Waiting ? "No desktop confirmation. Check the saved shortcuts." :
                             keys_reply == Keys::Reply::Failed ? "Could not save shortcuts." : keys_changed);
            return false;
        }

        bool commit_account() {
            if (draft.shortcuts) {
                keys_applied = publish_keys(false);
                if (!keys_applied || !verify()) return false;
            }
            // Hold the same per-account lock as file pickers through commit.
            // Recheck the reviewed paths against the final XDG configuration.
            ProfileIO::ProfileFile places(Places::name());
            auto current_places = [&] {
                const auto &edit = *draft.bookmarks;
                return settings_matches(edit.guard.source.c_str(), &edit.guard.version) &&
                    edit.plan.matches(bookmark_mapping(journal.path(SETTINGS_DIRS), journal.path(SETTINGS_XDG)));
            };
            if (draft.bookmarks) {
                Places::DB::Bookmarks current;
                const auto &base = draft.bookmarks->plan.base;
                if (places.open_locked(true) != ProfileRead::Loaded ||
                    ProfileIO::snapshot(places, current, Places::DB::load) !=
                        (base.file.base.filesystem ? ProfileRead::Loaded : ProfileRead::Missing) ||
                    current != base.entries || !current_places()) {
                    save_error_ = tr(bookmark_error);
                    return false;
                }
            }
            EditorTransfer::Lock editor_lock;
            if (draft.editor && !editor_lock.prepare(draft.editor->base)) {
                save_error_ = tr(editor_error);
                return false;
            }
            if (draft.session && !region_history.stage(session_update_)) {
                save_error_ = tr("Cannot save regional undo history.");
                return false;
            }
            if (cancelled || !journal.commit()) return false;
            if (draft.session && !journal.error && !region_history.finish(session_update_))
                journal.error = "Settings saved. Restart Settings to verify regional undo history.";
            if (draft.bookmarks) {
                auto desired = draft.bookmarks->plan.result();
                std::string error;
                auto result = places.publish([&](FILE *stream) { return Places::DB::write_profile(stream, desired); },
                    [&](const std::string &, int) { return current_places(); }, error,
                    [&](int fd, const std::string &) {
                        Places::DB::Bookmarks checked;
                        return Places::DB::load(fd, checked) && checked == desired;
                    });
                bookmarks_unsynced = result == ProfileSave::PublishedUnsynced;
                bookmarks_failed = !bookmarks_unsynced && result != ProfileSave::Saved;
            }
            // The flushed Settings draft survives interruption. Publish only
            // after commit so rollback never replaces a newer editor profile.
            if (draft.editor) {
                const auto &edit = *draft.editor;
                auto result = edit.guard.source.empty() || settings_matches(edit.guard.source.c_str(), &edit.guard.version)
                    ? editor_lock.publish(edit.desired) : ProfileSave::Conflict;
                editor_unsynced = result == ProfileSave::PublishedUnsynced;
                editor_failed = !editor_unsynced && result != ProfileSave::Saved;
            }
            return true;
        }

        void run() {
            // A live input trial never publishes files or creates a restore point.
            // The X11 thread checks the locked profile at installation; release
            // it before the prompt and verify the same revision again on Keep.
            if (draft.input_action != LiveAction::None) {
                if (handoff(Phase::Preview)) {
                    EffectiveSession::Profile profile;
                    committed = profile.read(ProfileIO::profile_directory(), XdgRegistry::defaults_path(), true) &&
                        session_same_version(&profile.file.base, &draft.input_version) &&
                        !session_difference(&profile.values, &draft.saved_region_) && !cancelled;
                }
                phase = Phase::Done;
                return;
            }
            if (read_terminal() && journal.begin(false, ProfileIO::profile_directory(), XdgRegistry::defaults_path()) &&
                prepare() && stage_history() &&
                (!draft.session || draft.active_restore || !(session_difference(&session_choices_.reviewed, &merged_region_) & RegionalProfiles::keyboard) ||
                 handoff(Phase::Keyboard)) && (draft.mode.empty() || handoff(Phase::Preview))) {
                phase = Phase::Writing;
                SettingsPresets::Store regions;
                committed = publish(regions) && handoff(Phase::Published) && track_display() && verify() && !cancelled && commit_account();
            }
            if (!committed) {
                if (keys_applied) {
                    // Never compensate over a later writer. A successful undo
                    // has its own revision; rebase the retained draft on it.
                    keys_restored = publish_keys(true);
                    if (!keys_restored || keys_uncertain) restored = false;
                }
                if (cancelled && importing()) save_error_ = tr("Wallpaper import cancelled.");
                phase = Phase::Undoing;
                for (auto it = undo_.rbegin(); it != undo_.rend(); ++it)
                    if (!(*it)()) restored = false;
                if (!journal.rollback_startup()) restored = false;
                if (restored && !journal.discard()) restored = false;
                if (journal.error) {
                    if (!save_error_.empty()) save_error_ += " ";
                    save_error_ += tr(journal.error);
                }
            }
            // Workspaces have an independent desktop writer and lock. Publish
            // only after the account commit, never roll back over a panel edit.
            // The flushed per-field draft covers a crash on either side of save.
            if (committed && draft.workspaces) {
                const auto &edit = *draft.workspaces;
                auto profile = edit.base.profile;
                auto result = edit.base.matches() && (edit.guard.source.empty() ||
                    settings_matches(edit.guard.source.c_str(), &edit.guard.version))
                    ? profile.save(edit.desired.names, edit.desired.startup) : ProfileSave::Conflict;
                workspace_unsynced = result == ProfileSave::PublishedUnsynced;
                workspace_failed = !workspace_unsynced && result != ProfileSave::Saved;
            }
            if (committed && draft.rules) {
                const auto &edit = *draft.rules;
                auto result = edit.sources_match() ? PlacementStore::update_rules(edit.base, edit.changes)
                                                      : ProfileSave::Conflict;
                rules_unsynced = result == ProfileSave::PublishedUnsynced;
                rules_failed = !rules_unsynced && result != ProfileSave::Saved;
            }
            // The journal commit is irreversible. A failed history rename
            // must never initiate rollback or expose an uncommitted stage.
            history_warning = !history.finish(committed || (keys_applied && !keys_restored));
            if (mime_published && (committed || mime_rolled_back) && mime_history.finish(committed))
                mime_warning = history_warning = true;
            finish_wallpaper();
            undo_.clear();
            viewer_lock.reset();
            system_lock_.release();
            session_lock_.release();
            journal.release();
            // Never present a transient definition from our own rolled-back write.
            if (restored && startup_conflict) {
                SettingsCatalog::Startup entries;
                if (int error = SettingsCatalog::read_startup(entries)) {
                    startup_conflict.reset();
                    save_error_ = tr("Read failed: ") + tr(strerror(error));
                } else if (auto current = find_startup(entries, startup_conflict->id)) startup_conflict->external = *current;
            }
            phase = Phase::Done;
        }

        CatalogWorker *catalog_worker{};
        LatestWorker<StorageRequest> *storage_worker{};
        bool start(CatalogWorker *worker_to_drain, LatestWorker<StorageRequest> &storage) {
            storage_worker = &storage;
            catalog_worker = worker_to_drain;
            started = !pthread_create(&worker, nullptr, [](void *p) -> void * {
                auto &tx = *static_cast<Transaction *>(p);
                if (tx.catalog_worker) tx.catalog_worker->wait_idle();
                tx.storage_worker->wait_idle();
                tx.run();
                return nullptr;
            }, this);
            return started;
        }

        ~Transaction() {
            if (started) {
                resume(Phase::Undoing);
                pthread_join(worker, nullptr);
            }
            pthread_cond_destroy(&wake);
            pthread_mutex_destroy(&mutex);
        }

    };

    void resolve_startup(const StartupConflict &conflict, bool close_after) {
        const auto &current = conflict.external;
        auto decide = [this, conflict, close_after](bool keep) {
            startup_choices_[conflict.id] = {conflict.id, conflict.local, conflict.external, keep};
            continue_apply(close_after);
        };
        std::string definition = tr("Startup entry removed");
        std::string external = tr("(missing)");
        if (current) {
            const auto &app = startup_program(*current);
            definition = app.exec.empty() ? current->app.desktop_file : app.exec;
            if (app.terminal) definition = tr("Terminal") + ": " + definition;
            if (!app.path.empty()) definition += "  •  " + app.path;
            external = current->editable ? startup_label(current->preference()) :
                current->active() ? tr("On") + tr(" (read only)") : tr("Unavailable");
        }
        auto title = tr("Conflict: ") + conflict.id;
        if (current && !startup_program(*current).name.empty()) title += "  •  " + startup_program(*current).name;
        auto message = definition + "\n" + tr("Local: ") + startup_label(conflict.local) + tr("  •  Current: ") + external;
        auto accept = [decide] { decide(false); };
        if (!current || !current->editable || conflict.id == repair_.id)
            mode_dialog_->present(title, message, tr("Use external"), accept);
        else
            mode_dialog_->present(title, message, tr("Keep mine"), [decide] { decide(true); },
                                  tr("Use external"), accept);
    }

    void resolve_config(bool close_after) {
        auto conflict = *config_conflict_;
        config_conflict_.reset();
        auto decide = [this, conflict, close_after](bool keep) mutable {
            conflict.keep = keep;
            config_choices_[conflict.key] = conflict;
            continue_apply(close_after);
        };
        mode_dialog_->present(tr("Conflict: ") + tr(field_names[conflict.key]),
            tr("Local: ") + (conflict.local.empty() ? tr("(remove)") : conflict.local) +
            tr("\nExternal: ") + conflict.external.value_or(tr("(missing)")),
            tr("Keep mine"), [decide]() mutable { decide(true); }, tr("Use external"), [decide]() mutable { decide(false); });
    }
    void resolve_session(bool close_after) {
        unsigned field = session_conflicts_ & -session_conflicts_;
        const auto &local = pending_region_, &external = session_choices_.reviewed;
        auto ask = [this, field, close_after](std::string name, std::string mine, std::string theirs) {
            mode_dialog_->present(tr("Conflict: ") + name,
                tr("Local: ") + mine + tr("\nExternal: ") + theirs,
                tr("Keep mine"), [this, field, close_after] {
                    session_choices_.local |= field;
                    continue_apply(close_after);
                }, tr("Use external"), [this, field, close_after] {
                    session_choices_.external |= field;
                    continue_apply(close_after);
                });
        };
        switch (field) {
            case SESSION_LANG: return ask(tr("Language"), local.lang + sizeof("LANG=") - 1,
                                          external.lang + sizeof("LANG=") - 1);
            case SESSION_ZONE: return ask(tr("Time zone"), local.zone + sizeof("TZ=") - 1,
                                          external.zone + sizeof("TZ=") - 1);
            case SESSION_LAYOUT: return ask(tr("Keyboard layout"), session_layout(&local), session_layout(&external));
            case SESSION_REPEAT: return ask(tr("Key repeat"), local.input.repeat ? tr("On") : tr("Off"),
                                            external.input.repeat ? tr("On") : tr("Off"));
            case SESSION_DELAY: return ask(tr("Repeat delay"), delay_label(local.input), delay_label(external.input));
            case SESSION_RATE: return ask(tr("Repeat rate"), rate_label(local.input), rate_label(external.input));
            case SESSION_ACCEL: return ask(tr("Pointer speed"), std::to_string(local.input.acceleration) + "x",
                                           std::to_string(external.input.acceleration) + "x");
            case SESSION_THRESHOLD: return ask(tr("Pointer threshold"), std::to_string(local.input.threshold) + " px",
                                               std::to_string(external.input.threshold) + " px");
            case SESSION_DPMS: return ask(tr("Screen power"), power_label(local.dpms_minutes),
                                          power_label(external.dpms_minutes));
        }
    }

    static X11Backend::InputControls profile_controls(session_input_t input) {
        return {input.repeat != 0, input.acceleration, 1, input.threshold,
                input.delay_ms, session_repeat_interval(input)};
    }

    void resolve_terminal(bool close_after) {
        terminal_merge_.resolve(*mode_dialog_, [this, close_after] { continue_apply(close_after); }, tr);
        for (const auto &child : mode_dialog_->children()) {
            if (auto action = std::dynamic_pointer_cast<Button>(child)) action->set_text(tr(action->text()));
        }
    }

    void resolve_appearance(bool close_after) {
        const auto &c = appearance_merge_.conflict;
        mode_dialog_->present(tr("Conflict: ") + tr(c.field), tr("Local: ") + tr(c.local) + tr("\nExternal: ") + tr(c.external),
            tr("Keep mine"), [this, close_after] {
                appearance_merge_.resolve(true);
                continue_apply(close_after);
            }, tr("Use external"), [this, close_after] {
                appearance_merge_.resolve(false);
                continue_apply(close_after);
            });
    }

    using Phase = Transaction::Phase;
    std::unique_ptr<Transaction> transaction_;
    uint64_t generation_{};
    unsigned transaction_serial_{};
    TimerId save_timer_{};
    std::chrono::steady_clock::time_point preview_deadline_{};
    std::string old_layout_;
    X11Backend::InputControls old_controls_{};

    bool activate_session(const session_settings_t &region, const std::string &layout,
                          const X11Backend::InputControls &controls) {
        auto &backend = X11Backend::instance();
        bool mapped = backend.keyboard_layout() == layout || backend.set_keyboard_layout(layout);
        // Changing the XKB map may reset repeat. Always apply controls last.
        bool applied = backend.set_input_controls(controls);
        bool activated = !export_session_settings(&region) && !load_session_settings();
        return mapped && applied && activated;
    }

    // Preview and publication must install the same subset. In particular a
    // language-only switch must not reset a live keyboard or pointer adjustment.
    static EffectiveSession::Keyboard keyboard_target(const Transaction &tx, EffectiveSession::Keyboard current) {
        unsigned rows = tx.draft.regional ? tx.draft.regional->rows : ~0u;
        auto controls = profile_controls(tx.merged_region_.input);
        if (rows & (1u << PROFILE_LAYOUT)) current.layout = session_layout(&tx.merged_region_);
        if (rows & (1u << PROFILE_REPEAT)) current.controls.repeat = controls.repeat;
        if (rows & (1u << PROFILE_DELAY)) current.controls.delay_ms = controls.delay_ms;
        if (rows & (1u << PROFILE_RATE)) current.controls.interval_ms = controls.interval_ms;
        return current;
    }

    void accept_publication(Transaction &tx) {
        const bool trial = !tx.draft.mode.empty();
        if (trial && (transaction_serial_ != serial_ || tx.draft.mode != requested_.key || !trial_current()))
            return cancel_preview();
        if (tx.draft.session) {
            tx.activation_before = desktop_.read(tx.session_update_.parent);
            auto &backend = X11Backend::instance();
            auto layout = backend.keyboard_layout();
            if (layout.empty() || !backend.input_controls(old_controls_)) {
                save_error_ = tr("Cannot read current input settings.");
            } else if (tx.draft.regional && region_live_ != live_region(tx.draft.saved_region_)) {
                save_error_ = tr("Settings changed. Refresh and try again.");
            } else {
                old_layout_ = layout;
                auto target = keyboard_target(tx, {layout, old_controls_});
                auto region = tx.merged_region_;
                if (tx.draft.regional) RegionalProfiles::copy(region, tx.old_region_, ~tx.draft.regional->rows);
                else target.controls = profile_controls(region.input);
                if (!activate_session(region, target.layout, target.controls))
                    save_error_ = tr("Cannot activate session settings.");
            }
        }
        if (!save_error_.empty() || (trial && !trial_current())) {
            if (trial) cancel_preview();
            else tx.resume(Phase::Undoing);
        } else if (trial) {
            decision_ = Decision::Keep;
            X11Backend::instance().decide_mode(window_.backend_handle(), serial_, true);
        } else tx.resume(Phase::Committing);
    }

    void preview_regional_keyboard(Transaction &tx) {
        if (keyboard_trial_) {
            if (!mode_dialog_->is_visible() || std::chrono::steady_clock::now() >= keyboard_deadline_)
                finish_keyboard(false);
            return;
        }
        if (!observed_keyboard_.read()) {
            save_error_ = tr("Cannot read current input settings.");
            return tx.resume(Phase::Undoing);
        }
        effective_account_ = SettingsCatalog::environment();
        auto target = keyboard_target(tx, observed_keyboard_);
        trial_action_ = LiveAction::Regional;
        keyboard_trial_ = target;
        if (!target.install()) {
            finish_keyboard(false);
            if (observed_keyboard_.matches()) save_error_ = tr("Cannot activate session settings.");
            return;
        }
        keyboard_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        mode_dialog_->present(tr("Keep these input settings?"), target.layout + " · " + repeat_text(target.controls) +
            tr("\nReverts automatically after 15 seconds."), tr("Keep changes"), [this] { finish_keyboard(true); });
    }

    void advance_input(Transaction &tx, Phase phase) {
        if (phase == Phase::Preview && !tx.cancelled) {
            if (!keyboard_trial_) {
                if (auto error = apply_keyboard(tx.draft.input_action)) {
                    save_error_ = tr(error);
                    return tx.resume(Phase::Undoing);
                }
                keyboard_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(15);
                mode_dialog_->present(tr("Keep these input settings?"), tx.draft.input_prompt +
                    tr("\nReverts automatically after 15 seconds."), tr("Keep changes"), [this] { finish_keyboard(true); });
            } else if (!mode_dialog_->is_visible() || std::chrono::steady_clock::now() >= keyboard_deadline_) {
                finish_keyboard(false);
            }
        }
        if (phase != Phase::Done) return;
        Application::instance()->cancel_timer(save_timer_);
        bool accepted = tx.committed && input_keep_ && keyboard_trial_ && keyboard_trial_->matches();
        bool restored = !accepted && keyboard_trial_ && restore_input();
        keyboard_trial_.reset();
        transaction_.reset();
        saving_ = false;
        mode_dialog_->dismiss();
        mode_wait_->set_visible(false);
        window_.set_focus_scope(nullptr);
        select_tab(effective_tab_);
        if (!save_error_.empty()) return set_status(save_error_, true);
        set_status(tr(accepted ? "Settings applied." : !restored ? "Input changed. Check current values." :
            input_keep_ ? "Profile changed. Input restored." : "Input restored."), !accepted && (input_keep_ || !restored));
    }

    // A transaction owns the form until both the WM and worker have finished.
    // The release/acquire phase handoff exposes results only while parked or done.
    void advance_save(uint64_t generation) {
        if (!transaction_ || transaction_->draft.generation != generation) return;
        auto &tx = *transaction_;
        auto phase = tx.phase.load();
        const bool stale = generation != generation_ || session_difference(&pending_region_, &tx.draft.form_region);
        if (tx.draft.active_restore && (phase == Phase::CheckDesktop || phase == Phase::Published)) {
            // Only the desktop activates the published profile. Never install
            // the unselected (possibly rejected) keyboard settings here.
            if (stale || !current_recovery(*tx.draft.active_restore)) {
                save_error_ = tr("Desktop report or account changed. Review Active session again.");
                return tx.resume(Phase::Undoing);
            }
            return tx.resume(phase == Phase::Published ? Phase::Committing : Phase::Writing);
        }
        if (phase == Phase::Shortcuts || phase == Phase::RestoreKeys) {
            if (shortcut_timer_ || tx.cancelled) return;
            const auto &edit = *tx.draft.shortcuts;
            bool undo = phase == Phase::RestoreKeys;
            const auto &from = undo ? tx.published_keys : edit.base;
            if (!from.matches()) return shortcut_reply(Keys::Reply::Changed);
            auto *owner = static_cast<X11WindowData *>(window_.backend_handle());
            uint64_t token{};
            if (!owner || getentropy(&token, sizeof token) || !token) return shortcut_reply(Keys::Reply::Failed);
            auto next = undo ? edit.base.profile : edit.desired;
            next.base = from.profile.revision;
            next.revision = std::to_string(token);
            return send_keys(next, token, owner);
        }
        if (tx.draft.input_action != LiveAction::None) {
            if (stale && phase != Phase::Done) tx.resume(Phase::Undoing);
            return advance_input(tx, phase);
        }
        if (phase == Phase::Keyboard && !tx.cancelled) {
            if (!stale) return preview_regional_keyboard(tx);
            if (keyboard_trial_) return finish_keyboard(false);
            return tx.resume(Phase::Undoing);
        }
        if (stale && !tx.cancelled && phase != Phase::Done && phase != Phase::Committing &&
            !(pending_mode_ && decision_ == Decision::Keep)) {
            if (pending_mode_) cancel_preview();
            else tx.resume(Phase::Undoing);
        }
        if (pending_mode_ && decision_ == Decision::Pending &&
            (phase == Phase::Undoing || phase == Phase::Done ||
             (phase == Phase::Writing && std::chrono::steady_clock::now() >= preview_deadline_))) {
            cancel_preview();
            set_status(tr("Restoring settings…"));
        }
        if (phase == Phase::Preview && !tx.cancelled && !pending_mode_) {
            if (tx.draft.reapply_display || mode_key_ == tx.draft.mode) start_preview();
            if (!pending_mode_) {
                save_error_ = tr("Selected display mode unavailable.");
                tx.resume(Phase::Undoing);
            }
        } else if (phase == Phase::Published && !tx.cancelled && (!pending_mode_ || decision_ == Decision::Pending)) {
            accept_publication(tx);
        } else if (phase == Phase::Done && !pending_mode_) {
            Application::instance()->cancel_timer(save_timer_);
            auto finished = std::move(transaction_);
            mode_wait_->set_visible(false);
            window_.set_focus_scope(nullptr);
            if (tx.keys_restored && shortcut_draft_) shortcut_base_ = shortcut_draft_->base = tx.restored_keys;
            if (tx.committed && (tx.keys_uncertain || tx.journal.error || tx.history_warning || tx.workspace_unsynced || tx.rules_unsynced || tx.editor_unsynced)) draft_store_.preserve();
            if (tx.committed && tx.keys_applied) {
                shortcut_draft_.reset();
                read_shortcuts();
                reset_key_preview();
            }
            if (tx.committed && tx.draft.session && !tx.draft.active_restore && (!tx.draft.regional || (tx.draft.regional->rows & (1u << PROFILE_LANGUAGE))))
                apply_language(tx.merged_region_);
            if (tx.committed && !stale) finish_save(tx);
            else if (tx.committed) {
                saving_ = close_after_save_ = false;
                if (tx.draft.session) X11Backend::instance().notify_session_settings();
                set_status(tr("Previous settings saved. New edits are still pending."));
            } else report_failure(tx, stale);
            if (tx.committed && tx.journal.error) set_status(tr(tx.journal.error), true);
            if (tx.committed && tx.history_warning) set_status(tr(tx.mime_warning ? "Settings saved. Check association history before retrying." :
                "Settings saved. Restore point publication could not be confirmed."), true);
            if (tx.workspace_failed) set_status(tr("Workspaces not saved. Draft retained. Review the current profile."), true);
            if (tx.committed && tx.keys_uncertain) set_status(tr(tx.keys_reply == Keys::Reply::Waiting ?
                "No desktop confirmation. Check the saved shortcuts." : "Shortcuts active but disk sync failed."), true);
            if (tx.workspace_unsynced) set_status(tr("Workspaces published. Synchronization not confirmed."), true);
            if (tx.rules_failed) set_status(tr(rule_error), true);
            if (tx.rules_unsynced) set_status(tr("Workspace rules published. Synchronization not confirmed."), true);
            if (tx.editor_failed) set_status(tr("SzpontEdit defaults not saved. Draft retained."), true);
            if (tx.bookmarks_failed) set_status(tr("Bookmarks not saved. Draft retained."), true);
            if (tx.bookmarks_unsynced) set_status(tr("Bookmarks saved. Synchronization not confirmed."), true);
            if (tx.editor_unsynced) set_status(tr("SzpontEdit defaults published. Synchronization not confirmed."), true);
            if (active_tab_ == system_tab_) refresh_live_stats();
            if (active_tab_ == effective_tab_) {
                read_effective();
                if (tx.committed && tx.draft.reapply_display && !preview_matches())
                    set_status(tr("Display verification failed."), true);
            }
            if (!mode_dialog_->is_visible()) refresh_catalog();
        }
    }

    void report_failure(Transaction &tx, bool stale) {
        bool restored = tx.restored;
        if (tx.mode_kept) {
            // A failed disk rollback must not strand the user in the trial mode.
            bool reverted = restore_trial();
            if (!tx.display_restored || !reverted) {
                restored = false;
                save_error_ = tr("Cannot undo display profile. Check settings.");
            }
            refresh_modes();
        }
        if (tx.external_region && !tx.draft.active_restore) {
            const auto &r = *tx.external_region;
            apply_language(r);
            restored = activate_session(r, session_layout(&r), profile_controls(r.input)) && restored;
            X11Backend::instance().notify_session_settings();
        } else if (!old_layout_.empty()) {
            restored = activate_session(tx.old_region_, old_layout_, old_controls_) && restored;
            if (tx.restored) X11Backend::instance().notify_session_settings();
        }
        if (tx.terminal_merge_.conflicted() || !tx.appearance_merge_.conflict.field.empty()) {
            auto separator = tx.save_error_.find(": ");
            if (separator != std::string::npos && polish_ui)
                tx.save_error_ = tr("Conflict: ") + tr(tx.save_error_.substr(separator + 2));
        }
        if (!tx.save_error_.empty()) {
            if (!save_error_.empty()) save_error_ += " ";
            save_error_ += tr(tx.save_error_);
        }
        if (save_error_.empty()) save_error_ = tr("Could not save settings.");
        bool close_after = close_after_save_;
        saving_ = close_after_save_ = false;
        if (!restored) draft_store_.preserve();
        else if (tx.keys_restored) flush_draft();
        // The WM reverted the trial (or track_display undid a late Keep).
        // Do not retry a rejected preset mode on the next unrelated Apply.
        if (!stale && imported_screen_ && imported_screen_->named && !tx.draft.mode.empty() &&
            transaction_serial_ == serial_ && serial_ && tx.draft.mode == requested_.key) {
            imported_screen_.reset();
            mode_key_.clear();
            // A versioned restore can replace the profile inode. Take a new
            // baseline for the next explicit selection, never reuse its old token.
            if (tx.display_restored && named_screen_) set_screen_source({}, named_screen_);
            else refresh_modes();
            refresh_review();
            if (active_tab_ == presets_tab_) preview_preset();
            if (restored) flush_draft();
        }
        if (stale) {
            set_status(restored ? tr("Draft changed. Apply again.") : tr("Rollback incomplete. ") + save_error_, true);
            return;
        }
        session_conflicts_ = tx.session_conflicts_;
        session_choices_ = tx.session_choices_;
        config_conflict_ = std::move(tx.config_conflict_);
        terminal_merge_ = std::move(tx.terminal_merge_);
        appearance_merge_ = std::move(tx.appearance_merge_);
        set_status(restored ? save_error_ : tr("Rollback incomplete. ") + save_error_, true);
        if (!restored) {
            mode_dialog_->present(tr("Rollback incomplete"), save_error_ + tr("\nCheck current settings before retrying."),
                                  tr("Review"), [this] { update(); });
        } else if (!tx.changed_pin.empty()) {
            if (portable_) {
                select_tab(presets_tab_);
                refresh_import_pins(tx.changed_pin);
            }
            set_status(tx.changed_pin + ": " + tr("Preview changed. Review the differences again."), true);
        } else if (session_conflicts_) resolve_session(close_after);
        else if (config_conflict_) resolve_config(close_after);
        else if (tx.startup_conflict) {
            if (imported_startup_.count(tx.startup_conflict->id)) {
                for (auto &row : startup_rows_) if (row.id == tx.startup_conflict->id) row.conflict = true;
                if (portable_) preview_preset();
                set_status(save_error_ + " " + tr("Revert the startup draft and import again."), true);
            } else resolve_startup(*tx.startup_conflict, close_after);
        }
        else if (terminal_merge_.conflicted()) resolve_terminal(close_after);
        else if (!appearance_merge_.conflict.field.empty()) resolve_appearance(close_after);
        else if (!tx.app_conflict_.empty()) {
            auto mime = tx.app_conflict_;
            if (imported_apps_.count(mime)) {
                set_status(mime + ": " + tr(profile_changed), true);
                update();
                return;
            }
            mode_dialog_->present(tr("Default changed: ") + type_label(mime),
                tr("Keep your draft to overwrite on the next Apply,\nor use the external choice for this type only."),
                tr("Keep mine"), [this, mime, version = tx.conflict_version_] {
                    app_base_[mime] = version;
                    inherited_base_.erase(mime);
                    flush_draft();
                    refresh_review();
                    set_status(tr("Draft kept. Apply to overwrite ") + type_label(mime) + ".");
                }, tr("Use external"), [this, mime] {
                    discard_app(mime);
                    flush_draft();
                    app_versions_.clear();
                    displayed_mime_.clear();
                    if (active_tab_ == apps_tab_) refresh_catalog();
                    mark_dirty(false);
                    refresh_review();
                    set_status(tr("Using external choice for ") + type_label(mime) + ".");
                });
        }
        update();
    }

    void finish_save(Transaction &tx) {
        const auto mask = tx.draft.sections;
        if (portable_) {
            // Keep the preview usable for another selection after our own save.
            for (auto &profile : backup_profiles_) {
                if (tx.draft.session && profile.path == tx.session_update_.path)
                    profile.base = tx.session_update_.published;
                for (const auto &[path, version] : tx.profiles)
                    if (profile.path == path) profile.base = version;
            }
        }
        if (!imported_fields_.empty()) {
            auto fields = current_preset().fields();
            for (auto it = imported_fields_.begin(); it != imported_fields_.end();) {
                if ((mask & field_section(fields[it->first])) || (tx.draft.regional && it->first < RegionalProfiles::count &&
                    (tx.draft.regional->rows & (1u << it->first)))) {
                    it = imported_fields_.erase(it);
                    continue;
                }
                // A partial review can publish only one part of session.conf.
                auto &profile = it->second.profile;
                if (tx.draft.session && profile.path == tx.session_update_.path &&
                    session_same_version(&profile.base, &tx.session_update_.base))
                    profile.base = tx.session_update_.published;
                ++it;
            }
        }
        if (tx.mode_kept) {
            if (screen_profile_.path == tx.display_before.path) screen_profile_.base = tx.display_before.published;
            if (!tx.draft.reapply_display) {
                imported_screen_.reset();
                mode_key_.clear();
            }
            refresh_modes();
        }
        bool regional = tx.draft.regional || ((mask & Region) && region_dirty_) || !tx.draft.dirs_path.empty();
        if (tx.draft.session) {
            previous_region_.reset(); // Refresh from the committed account under both locks.
            if (tx.draft.regional) {
                unsigned rows = tx.draft.regional->rows;
                RegionalProfiles::copy(saved_region_, tx.merged_region_, rows);
                RegionalProfiles::copy(pending_region_, tx.merged_region_, rows);
                region_undo_->set_checked(false, false);
                sync_display_input();
                sync_region();
                region_changed();
            }
            copy_sections(saved_region_, tx.merged_region_, mask);
            copy_sections(pending_region_, tx.merged_region_, mask);
            if (tx.draft.active_restore) {
                const unsigned selected = tx.draft.active_restore->fields;
                const unsigned edited = session_difference(&saved_region_, &pending_region_);
                EffectiveSession::copy_fields(saved_region_, tx.merged_region_, selected);
                EffectiveSession::copy_fields(pending_region_, tx.merged_region_, selected & ~edited);
                sync_display_input();
                sync_region();
                region_changed();
            }
            if (mask & (Input | Screen)) sync_display_input();
            if (mask & Region) sync_region();
            X11Backend::instance().notify_session_settings();
        }
        if (tx.draft.appearance) {
            load_appearance(tx.published_app, &tx.effective_app);
            sync_appearance();
        }
        if (tx.draft.terminal) {
            saved_terminal_ = tx.published_terminal;
            terminal_.load(saved_terminal_);
            preview_terminal();
        }
        if (tx.draft.sys_dirty_) {
            for (int file = HostFile; file <= ServicesFile; ++file)
                config_base_[file] = std::move(tx.config_pending_[file]);
            sync_configs(HostFile, ServicesFile);
            sys_dirty_ = false;
        }
        if (tx.draft.login_dirty_) {
            config_base_[LoginFile] = std::move(tx.config_pending_[LoginFile]);
            sync_configs(LoginFile, LoginFile);
            login_dirty_ = false;
        }
        if (!tx.draft.dirs_path.empty()) {
            discard_move_preview();
            config_base_[DirsFile] = std::move(tx.config_pending_[DirsFile]);
            dir_defaults_ = std::move(tx.pending_defaults_);
            auto root = dirs_path_.substr(0, dirs_path_.rfind('/'));
            if (!selector_base_.empty() || root != std::string(getenv("HOME")) + "/.config") selector_base_ = root;
            sync_configs(DirsFile, DirsFile);
        }
        for (auto app : Searches::apps) if (tx.draft.catalogs[app]) reset_catalog(app);
        if (tx.draft.catalogs[Searches::Files]) reset_file_export(false);
        if (tx.draft.searches) {
            search_draft_.reset();
            read_queries(std::move(backup_queries_));
            reset_query_export(false);
        }
        if (tx.draft.snippets) {
            clip_draft_.reset();
            read_clips(std::move(clips_.incoming));
            reset_export_text(false);
        }
        if (tx.draft.bookmarks && !tx.bookmarks_failed) {
            bookmark_draft_.reset();
            read_bookmarks();
        }
        if (tx.draft.rules && !tx.rules_failed) {
            rule_edit_ = {};
            refresh_rules();
            if (backup_rules_) preview_rules_ = live_rules_;
        }
        if (tx.draft.workspaces && !tx.workspace_failed) {
            workspace_draft_.reset();
            if (backup_workspaces_) workspace_readable_ = workspace_base_.capture();
        }
        if (tx.draft.editor && !tx.editor_failed) {
            editor_draft_.reset();
            if (backup_editor_) editor_readable_ = EditorTransfer::capture(editor_base_);
        }
        if (tx.draft.viewer) {
            viewer_draft_.reset();
            if (backup_viewer_) viewer_readable_ = ViewerTransfer::capture(viewer_base_);
        }
        if (tx.draft.emulator) {
            imported_emulator_.reset();
            emulator_base_.records.clear();
            if (!tx.draft.emulator->empty()) emulator_base_.records.push_back(*tx.draft.emulator);
            emulator_draft_.reset();
            show_emulators();
        }
        if (!tx.draft.apps.empty()) {
            for (const auto &[mime, id] : tx.draft.apps) discard_app(mime);
            reload_associations();
        }
        if (!tx.draft.startup_drafts.empty()) {
            startup_drafts_.clear();
            imported_startup_.clear();
            startup_choices_.clear();
            startup_valid_ = false;
            show_startup_list();
            if (!tx.draft.session) X11Backend::instance().notify_session_settings();
            if (portable_) refresh_startup_preview(preset_file_);
        }
        saving_ = false;
        if (active_tab_ == region_tab_ && tx.draft.session) {
            refresh_regions(region_name_);
            refresh_recovery();
        }
        refresh_review();
        if (active_tab_ == presets_tab_) {
            refresh_history();
            preview_preset();
        }
        if (tx.draft.active_restore) await_activation(tx.session_update_.parent, tx.session_update_.published, tx.draft.active_restore->source);
        else if (tx.draft.session) await_activation(tx.session_update_.parent, tx.session_update_.published, tx.activation_before);
        else set_status(regional ? tr("Saved. Sign in again for open apps.") : tr("Settings applied."));
        if (!flush_draft()) close_after_save_ = false;
        update();
        if (tx.keys_uncertain || tx.journal.error || tx.history_warning || tx.workspace_failed || tx.workspace_unsynced || tx.rules_failed || tx.rules_unsynced ||
            tx.editor_failed || tx.editor_unsynced || tx.bookmarks_failed || tx.bookmarks_unsynced) close_after_save_ = false;
        if (close_after_save_) {
            close_after_save_ = false;
            window_.close();
        }
    }

    void apply_all(bool close_after = false) {
        if (!close_after && active_tab_ == startup_tab_ && !repair_.id.empty()) {
            // Other recovered edits are not visible in the single-entry view.
            if (startup_drafts_.size() != 1 || !startup_drafts_.count(repair_.id) || repair_stale_ || !startup_valid_)
                return select_tab(review_tab_);
            return apply_sections(Startup, false);
        }
        apply_sections(!close_after && active_tab_ == review_tab_ ? selected_sections() : ~0u, close_after);
    }

    void apply_sections(unsigned mask, bool close_after) {
        if (shortcut_timer_) return;
        if (saving_ || trial_launching_ || recovering() || pending_mode_ || mode_dialog_->is_visible()) return;
        for (const auto &[section, edit] : review_imports_) if (mask & section) {
            select_tab(review_tab_);
            return set_status(tr("Backup, profile or folder changed. Review the import again."), true);
        }
        applying_ = mask;
        if (!applying_) return set_status(tr("Select a changed section."), true);
        session_choices_ = {};
        config_choices_.clear();
        startup_choices_.clear();
        config_conflict_.reset();
        terminal_merge_ = {};
        appearance_merge_ = {};
        continue_apply(close_after);
    }

    void continue_apply(bool close_after, const ScreenImport *replay = nullptr) {
        if (saving_ || pending_mode_) return;
        if (migration_busy_) return set_status(tr("Checking folder move…"));
        if ((applying_ & Folders) && dirs_dirty() && !migration_.state.empty() &&
            migration_.state != "idle" && migration_.state != "preview")
            return set_status(tr("Check folder move status first."), true);
        if (!flush_draft()) return;
        if (catalog_pending_ && (catalog_discard_ || catalog_view_ == CatalogView::Defaults)) {
            set_status(tr("Loading applications. Retry Apply."), true);
            return;
        }
        if (dirs_loading_) {
            set_status(tr("Loading folders…"));
            return;
        }
        if (browse_index_ >= 0) select_tab(active_tab_);
        std::string display_record;
        if (replay || ((applying_ & Screen) && !mode_key_.empty())) {
            refresh_modes();
            int i = mode_list_->selected();
            if (replay) {
                if (!mode_key_.empty() || !replay->field.profile.matches(replay->field.profile.base))
                    return set_status(tr("Conflict: display profile changed elsewhere."), true);
                selected_mode_ = replay->target;
            } else if (i < 0 || size_t(i) >= modes_.size() || modes_[i].key != mode_key_) {
                set_status(tr("Selected display mode unavailable. Select another or revert."), true);
                return;
            } else selected_mode_ = modes_[i];
            auto current = std::find_if(modes_.begin(), modes_.end(), [this](const auto &m) {
                return m.current && m.output == selected_mode_.output;
            });
            if (current == modes_.end()) return set_status(tr("Selected display mode unavailable."), true);
            previous_mode_ = *current;
            if (replay && !same_mode(previous_mode_, replay->current))
                return set_status(tr("Selected display mode unavailable."), true);
            if (imported_screen_ && (!same_mode(selected_mode_, imported_screen_->target) ||
                                     !same_mode(previous_mode_, imported_screen_->current)))
                return set_status(tr("Selected display mode unavailable. Select another or revert."), true);
            trial_routes_ = {{previous_mode_, selected_mode_}};
            group_trial_ = !replay && imported_screen_ && imported_screen_->portable;
            if (group_trial_) {
                if (!imported_screen_->available(modes_) || imported_screen_->others.size() >= SettingsTransfer::Screen::max_outputs)
                    return set_status(tr("Selected display mode unavailable. Select another or revert."), true);
                trial_routes_.insert(trial_routes_.end(), imported_screen_->others.begin(), imported_screen_->others.end());
            }
            display_record = "SzpontDisplay 3\n";
            for (const auto &route : trial_routes_)
                display_record += route.target.topology_id + "\t" + route.target.monitor_id + "\t" + route.target.key + "\n";
        }
        if ((applying_ & Look) && wallpaper_edited_ && !wall_preview_->valid()) {
            set_status(wall_preview_->validating() ? tr("Checking wallpaper. Please try again shortly.")
                                                   : tr("Wallpaper invalid or changed. Select a readable PNG or JPEG."), true);
            return;
        }
        invalidate_catalog();
        auto session = saved_region_;
        copy_sections(session, pending_region_, applying_);
        Transaction::Draft draft{++generation_, (applying_ & Screen) ? mode_key_ : std::string{}, display_record,
            config_base_, config_fields(), config_choices_,
            (applying_ & Services) && sys_dirty_, (applying_ & Login) && login_dirty_,
            session_difference(&saved_region_, &session) != 0, (applying_ & Term) && terminal_dirty(),
            (applying_ & Look) && dirty_, applying_, saved_region_, session, pending_region_,
            terminal_.draft(), saved_terminal_, appearance_draft(), saved_app_,
            {}, {}, {}, desktop_path_, emulator_base_, {}, {}, {}, {},
            (applying_ & Folders) && dirs_dirty() ? dirs_path_ : std::string{}, selector_base_, {}, {}, {}, {}, {}};
        if (draft.appearance && draft.appearance_draft.has_pinned_apps &&
            (!saved_app_.has_pinned_apps || draft.appearance_draft.pinned_apps != saved_app_.pinned_apps)) {
            for (const auto &id : split_csv(draft.appearance_draft.pinned_apps)) {
                auto it = imported_pins_.entries.find(id);
                if (it != imported_pins_.entries.end()) draft.pins.entries.insert(*it);
            }
        }
        if (!draft.dirs_path.empty()) for (const auto &[i, item] : imported_dirs_) {
            if (dir_value(dir_boxes_[i]->text()) != item.target.value) continue;
            draft.folders.push_back(item);
            draft.imports.push_back(item.field);
        }
        if (replay) {
            draft.reapply_display = true;
            draft.mode = replay->target.key;
            draft.display_base = replay->field.profile.base;
        } else if (!draft.mode.empty() && imported_screen_) {
            draft.display_base = imported_screen_->field.profile.base;
            if (!imported_screen_->field.source.empty()) draft.imports.push_back(imported_screen_->field);
        }
        if (!imported_fields_.empty()) {
            auto fields = current_preset().fields();
            auto saved = SettingsPresets::Draft{saved_region_, displayed_app_, saved_terminal_}.fields();
            for (const auto &[i, field] : imported_fields_)
                if ((applying_ & field_section(fields[i])) && fields[i].value == field.value &&
                    fields[i].value != saved[i].value) draft.imports.push_back(field);
        }
        for (auto app : Searches::apps) if ((applying_ & catalog_section(app)) && catalogs_[app].draft) {
            draft.catalogs[app] = catalogs_[app].draft;
            draft.imports.push_back(catalogs_[app].guard);
        }
        if ((applying_ & LauncherSection) && search_draft_) {
            draft.searches = search_draft_->edit;
            draft.imports.push_back(search_draft_->guard);
        }
        if ((applying_ & SnippetSection) && clip_draft_) {
            draft.snippets = clip_draft_;
            draft.imports.push_back(clip_draft_->guard);
        }
        if ((applying_ & DirectoryPlaces) && bookmark_draft_) {
            draft.bookmarks = bookmark_draft_;
            draft.imports.push_back(bookmark_draft_->guard);
        }
        if ((applying_ & Assignments) && !rule_edit_.changes.empty()) draft.rules = rule_edit_;
        if ((applying_ & ShortcutSection) && shortcut_draft_) draft.shortcuts = shortcut_draft_;
        if ((applying_ & Workspaces) && workspace_draft_) {
            draft.workspaces = workspace_draft_;
            if (!workspace_draft_->guard.source.empty()) draft.imports.push_back(workspace_draft_->guard);
        }
        if ((applying_ & Editor) && editor_draft_) {
            draft.editor = editor_draft_;
            if (!editor_draft_->guard.source.empty()) draft.imports.push_back(editor_draft_->guard);
        }
        if ((applying_ & Viewer) && viewer_draft_) {
            draft.viewer = viewer_draft_;
            if (!viewer_draft_->guard.source.empty()) draft.imports.push_back(viewer_draft_->guard);
        }
        if (applying_ & Apps) {
            draft.emulator = emulator_draft_;
            if (draft.emulator && imported_emulator_ && *draft.emulator == imported_emulator_->value)
                draft.imports.push_back(*imported_emulator_);
        }
        for (const auto &[mime, id] : app_drafts_) {
            bool repair = repairs_.count(mime);
            if (!(applying_ & (repair ? Repairs : Apps))) continue;
            draft.apps.emplace(mime, id);
            auto tested = tested_handlers_.find(mime);
            if (tested != tested_handlers_.end() && tested->second.id == id)
                draft.tested_handlers.emplace(mime, tested->second);
            for (const auto &r : trials_) {
                if (r.pid <= 0 || r.source != mime || r.proposed != id) continue;
                auto pin = tested_handlers_.find(r.file.path);
                if (pin == tested_handlers_.end()) continue;
                draft.tested_handlers.emplace(mime, pin->second);
                draft.samples.push_back(r);
            }
            draft.versions.emplace(mime, app_base_.at(mime));
            if (auto it = imported_apps_.find(mime); it != imported_apps_.end()) {
                draft.imports.push_back(it->second);
                draft.imports_mime = true;
            }
            if (repair) draft.repairs.emplace(mime, repairs_.at(mime));
        }
        if (applying_ & Startup) {
            draft.startup = startup_entries_;
            draft.startup_drafts = startup_drafts_;
            draft.startup_choices = startup_choices_;
            draft.startup_imports = imported_startup_;
        }
        if (draft.appearance && wallpaper_edited_) {
            draft.wallpaper = wall_preview_->source();
            if (draft.wallpaper->embedded || wall_copy_->is_checked()) {
                if (draft.wallpaper->destination.empty()) {
                    set_status(tr("Cannot prepare private wallpaper copy."), true);
                    return;
                }
                draft.appearance_draft.wallpaper = draft.wallpaper->destination;
            } else draft.wallpaper->destination.clear();
        }
        if (draft.mode.empty()) draft.displays = X11Backend::instance().display_modes();
        else draft.displays = modes_;
        start_transaction(std::move(draft), close_after);
    }

    void start_transaction(Transaction::Draft draft, bool close_after) {
        if (backup_busy_) return set_status(tr(preparing), true);
        transaction_ = std::make_unique<Transaction>(std::move(draft));
        transaction_->session_choices_ = session_choices_;
        transaction_->terminal_merge_ = terminal_merge_;
        transaction_->appearance_merge_ = appearance_merge_;
        if (!transaction_->start(catalog_worker_.get(), storage_worker_)) {
            transaction_.reset();
            set_status(tr("Cannot start settings worker. Retry Apply."), true);
            return;
        }
        transaction_serial_ = 0;
        old_layout_.clear();
        save_error_.clear();
        saving_ = true;
        close_after_save_ = close_after;
        mode_wait_->set_visible(true);
        window_.set_focused_widget(nullptr);
        window_.set_focus_scope(mode_wait_.get());
        set_status(tr("Saving settings…"));
        save_timer_ = Application::instance()->set_interval(30, [this, generation = generation_] {
            advance_save(generation);
        });
    }

    void load_appearance(const Appearance &profile, const Appearance *effective = nullptr) {
        imported_pins_ = {};
        local_pins_.reset();
        // Compare the raw profile on Apply, not the effective desktop defaults.
        saved_app_ = profile;
        pending_app_ = effective ? *effective : profile;
        if (!effective) load_desktop_defaults(pending_app_);
        normalize_appearance(pending_app_);
        displayed_app_ = pending_app_;
    }

    static void normalize_appearance(Appearance &look) {
        if (look.wallpaper.empty()) look.wallpaper = "auto";
        if (look.panel_height < 34) look.panel_height = 48;
        if (look.window_radius < 0) look.window_radius = 8;
        if (look.border_width < 0) look.border_width = 1;
    }

    Appearance appearance_draft() const {
        // A displayed fallback is not an override when editing another field.
        auto draft = pending_app_;
        if (draft.wallpaper == displayed_app_.wallpaper) draft.wallpaper = saved_app_.wallpaper;
        if (draft.taskbar_align == displayed_app_.taskbar_align) draft.taskbar_align = saved_app_.taskbar_align;
        if (draft.panel_height == displayed_app_.panel_height) draft.panel_height = saved_app_.panel_height;
        if (draft.window_radius == displayed_app_.window_radius) draft.window_radius = saved_app_.window_radius;
        if (draft.border_width == displayed_app_.border_width) draft.border_width = saved_app_.border_width;
        if (!draft.has_pinned_apps) draft.pinned_apps.clear();
        return draft;
    }

    static void load_desktop_defaults(Appearance &out, const SzpontDesktop::DesktopConfig *desktop = nullptr) {
        if (!out.has_pinned_apps) out.pinned_apps = desktop ? join_csv(desktop->pinned_apps) :
            join_csv(SzpontDesktop::DesktopConfig::load().pinned_apps);
        FILE *file = fopen("/etc/szpontdesktop.conf", "r");
        if (!file) return;
        char line[256];
        while (fgets(line, sizeof(line), file)) {
            std::string text(line);
            auto equals = text.find('=');
            if (equals == std::string::npos) continue;
            auto setting = trim(text.substr(0, equals));
            auto value = trim(text.substr(equals + 1));
            if (setting == "taskbar_align" && out.taskbar_align.empty() &&
                (value == "center" || value == "left")) out.taskbar_align = value;
            else if (setting == "panel_height" && out.panel_height == 0)
                out.panel_height = std::clamp(atoi(value.c_str()), 34, 64);
            else if (setting == "window_radius" && out.window_radius < 0)
                out.window_radius = std::clamp(atoi(value.c_str()), 0, 24);
            else if (setting == "border_width" && out.border_width < 0)
                out.border_width = std::clamp(atoi(value.c_str()), 0, 4);
        }
        fclose(file);
    }

    SzpontUI::Window &window_;
    std::vector<DisplayMode> modes_;
    DisplayMode selected_mode_, requested_, previous_mode_;
    std::vector<ScreenImport::Route> trial_routes_;
    bool group_trial_{};
    std::shared_ptr<ListBox> mode_list_{std::make_shared<ListBox>()};
    std::vector<std::pair<std::shared_ptr<SegmentedControl>, std::shared_ptr<SegmentedControl>>> terminal_choices_;

    std::shared_ptr<Button> button(const char *key) {
        auto control = std::make_shared<Button>(key);
        buttons_.emplace_back(control, key);
        return control;
    }

    std::shared_ptr<Button> mode_apply_{button("Apply mode")};
    std::shared_ptr<DialogPanel> mode_dialog_{std::make_shared<DialogPanel>()};
    std::shared_ptr<Widget> mode_wait_{std::make_shared<Widget>("DisplayWait")};
    unsigned serial_{};
    TimerId mode_response_timer_{};
    enum class Decision { Pending, Keep, Cancel } decision_{Decision::Pending};
    bool pending_mode_{false}, preview_{false};
    bool close_after_save_{false}, discard_{false};
    std::string mode_key_, save_error_;
    Appearance pending_app_, saved_app_, displayed_app_;
    AppearanceMerge appearance_merge_;
    ConnectionId appearance_connection_{};
    bool syncing_appearance_{false}, saving_{false};
    TerminalControls terminal_;
    std::shared_ptr<TerminalWidget> terminal_preview_{std::make_shared<TerminalWidget>(TerminalWidget::Mode::Preview)};
    TerminalProfile saved_terminal_;
    TerminalMerge terminal_merge_;
    ConnectionId terminal_connection_{};
    int terminal_tab_{-1};
    SystemSnapshot snapshot_;

    std::shared_ptr<TextBox> search_{std::make_shared<TextBox>()};
    std::vector<std::shared_ptr<SidebarNavButton>> tab_buttons_;
    std::vector<std::string> tab_titles_;
    std::vector<std::string> tab_subtitles_;
    std::vector<std::shared_ptr<TabPage>> pages_;
    std::shared_ptr<ScrollView> scroll_{std::make_shared<ScrollView>()};

    std::shared_ptr<Button> defaults_btn_{button("Defaults")};
    std::shared_ptr<Button> revert_btn_{button("Revert")};
    std::shared_ptr<Button> apply_btn_{button("Apply")};

    // Appearance controls
    std::vector<ThemeInfo> themes_list_;
    std::shared_ptr<ListBox> theme_listbox_{std::make_shared<ListBox>()};
    std::shared_ptr<ThemeSwatchesWidget> swatches_;
    std::shared_ptr<SegmentedControl> accent_seg_{std::make_shared<SegmentedControl>()};
    std::shared_ptr<SegmentedControl> scale_seg_{std::make_shared<SegmentedControl>()};
    std::shared_ptr<WallpaperPreviewWidget> wall_preview_;
    std::shared_ptr<Switch> wall_copy_{std::make_shared<Switch>("", false)};
    const bool wallpaper_only_;
    bool wallpaper_edited_{};
    std::shared_ptr<SegmentedControl> wall_preset_seg_{std::make_shared<SegmentedControl>()};
    std::shared_ptr<Button> browse_wall_btn_{button("Browse…")};
    std::shared_ptr<FilePicker> picker_;

    // Taskbar & Windows controls
    std::shared_ptr<SegmentedControl> taskbar_align_seg_{std::make_shared<SegmentedControl>()};
    std::shared_ptr<Slider> panel_height_slider_{std::make_shared<Slider>(34.0f, 64.0f, 48.0f)};
    int desktop_tab_{-1};
    std::vector<SzpontDesktop::XdgApp> catalog_;
    std::vector<std::string> pin_ids_, available_ids_;
    std::shared_ptr<TextBox> pin_search_{std::make_shared<TextBox>()};
    std::shared_ptr<ListBox> pinned_list_{std::make_shared<ListBox>()};
    std::shared_ptr<ListBox> available_list_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> pin_btn_{button("Pin to taskbar")};
    std::shared_ptr<Button> unpin_btn_{button("Unpin")};
    std::shared_ptr<Button> up_btn_{button("Move up")};
    std::shared_ptr<Button> down_btn_{button("Move down")};
    std::shared_ptr<SegmentedControl> radius_seg_{std::make_shared<SegmentedControl>()};
    std::shared_ptr<SegmentedControl> border_seg_{std::make_shared<SegmentedControl>()};

    // Display & Input controls
    std::shared_ptr<SegmentedControl> power_timeout_{std::make_shared<SegmentedControl>()};
    std::shared_ptr<Switch> kbd_repeat_switch_{std::make_shared<Switch>("", true)};
    std::shared_ptr<SectionCard> input_card_;
    std::shared_ptr<Slider> delay_slider_{std::make_shared<Slider>(SESSION_DELAY_MIN, SESSION_DELAY_MAX, session_input_defaults().delay_ms)};
    std::shared_ptr<Slider> rate_slider_{std::make_shared<Slider>(SESSION_RATE_MIN, SESSION_RATE_MAX, session_input_defaults().rate_hz)};
    std::shared_ptr<Slider> ptr_accel_slider_{std::make_shared<Slider>(1.0f, 8.0f, 2.0f)};
    std::shared_ptr<Slider> ptr_thresh_slider_{std::make_shared<Slider>(0.0f, 20.0f, 4.0f)};
    std::shared_ptr<TextBox> login_title_box_{std::make_shared<TextBox>()};
    std::shared_ptr<TextBox> login_user_box_{std::make_shared<TextBox>()};
    std::shared_ptr<Switch> login_root_switch_{std::make_shared<Switch>("", true)};
    int display_tab_{-1};

    // Network & Services controls
    std::shared_ptr<TextBox> hostname_box_{std::make_shared<TextBox>()};
    std::shared_ptr<TextBox> dns1_box_{std::make_shared<TextBox>()};
    std::shared_ptr<TextBox> dns2_box_{std::make_shared<TextBox>()};
    std::shared_ptr<Switch> svc_net_switch_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> svc_sshd_switch_{std::make_shared<Switch>("", true)};
    std::shared_ptr<Switch> svc_httpd_switch_{std::make_shared<Switch>("", true)};

    // System controls
    int system_tab_{-1};
    std::shared_ptr<SectionCard> memory_card_;
    std::shared_ptr<ProgressBar> mem_bar_;
    std::shared_ptr<Label> mem_label_;
    std::shared_ptr<Label> uptime_label_;

    Rect sidebar_rect_, header_rect_, footer_rect_, status_rect_;
    int active_tab_{0};
    std::string status_;
    bool status_error_{false};
    session_settings_t saved_region_{}, pending_region_{};
    session_choices_t session_choices_{};
    unsigned session_conflicts_{};
    std::shared_ptr<SegmentedControl> language_{std::make_shared<SegmentedControl>()};
    std::vector<std::string> zones_, filtered_zones_;
    std::shared_ptr<TextBox> zone_search_{std::make_shared<TextBox>()};
    std::shared_ptr<ListBox> timezone_{std::make_shared<ListBox>()};
    std::shared_ptr<SegmentedControl> keyboard_{std::make_shared<SegmentedControl>()};
    bool region_dirty_{false};
    int region_tab_{-1};
    int apps_tab_{-1};
    int startup_tab_{-1};
    StartupRepair repair_;
    bool repair_stale_{};
    std::shared_ptr<Label> repair_report_{std::make_shared<Label>()}, repair_note_{std::make_shared<Label>()};
    std::shared_ptr<Label> repair_command_{std::make_shared<Label>()};
    std::shared_ptr<Button> repair_reset_{button("Restore login defaults")};
    std::vector<XdgRegistry::AutostartEntry> startup_entries_;
    std::map<std::string, StartupPreference> startup_drafts_;
    bool syncing_startup_{};
    std::shared_ptr<SectionCard> startup_card_;
    std::shared_ptr<Slider> startup_order_{std::make_shared<Slider>(0, StartupSchedule::max_order, 50)};
    std::shared_ptr<Slider> startup_delay_{std::make_shared<Slider>(0, StartupSchedule::max_delay, 0)};
    std::shared_ptr<ListBox> startup_list_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> startup_up_{button("Move up")}, startup_down_{button("Move down")},
                            startup_defaults_{button("Reset schedule")};
    std::shared_ptr<Switch> startup_switch_{std::make_shared<Switch>("", false)};
    std::shared_ptr<Label> startup_source_{std::make_shared<Label>()}, startup_state_{std::make_shared<Label>()};
    int network_tab_{-1};
    std::shared_ptr<MimeList> mime_types_{std::make_shared<MimeList>()};
    std::shared_ptr<ListBox> emulator_list_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> discard_emulator_{button("Discard terminal choice")};
    std::string desktop_path_, inherited_emulator_;
    std::vector<std::string> emulators_;
    TerminalChoice emulator_base_;
    std::optional<std::string> emulator_draft_;
    bool emulator_ready_{}, editing_emulator_{};
    int mime_index_{};
    std::shared_ptr<ListBox> app_list_{std::make_shared<ListBox>()};
    std::shared_ptr<Label> current_app_{std::make_shared<Label>()};
    std::shared_ptr<Button> pin_app_{button("Pin current application to this account")};
    XdgRegistry::Choices app_drafts_;
    XdgRegistry::Versions app_base_;
    bool dirty_{false};
    bool sys_dirty_{false};
    bool login_dirty_{false};
};

const char *file_status(settings_file_state state) {
    switch (state) {
    case SETTINGS_BASE: return "original state";
    case SETTINGS_PUBLISHED: return "published by interrupted save";
    case SETTINGS_CHANGED: return "conflict: independent changes will be kept";
    case SETTINGS_PRESENT: return "present";
    case SETTINGS_ABSENT: return "absent";
    case SETTINGS_FOREIGN: return "unsafe owner or file type";
    case SETTINGS_UNREADABLE: return "cannot inspect";
    default: return "unknown";
    }
}

std::string console_path(std::string path) {
    for (char &c : path) if (static_cast<unsigned char>(c) < 32 || c == 127) c = '?';
    return path;
}

int settings_console(int argc, char **argv) {
    using Action = SettingsJournal::Action;
    polish_ui = uses_polish(session_settings(1));
    Action action;
    if (argc == 2 && !strcmp(argv[1], "--status")) action = Action::Status;
    else if (argc == 2 && !strcmp(argv[1], "--recover")) action = Action::Recover;
    else if (argc == 3 && !strcmp(argv[1], "--quarantine") && !strcmp(argv[2], "--confirm"))
        action = Action::Quarantine;
    else {
        puts("szpontsettings [FILE.szsettings | --startup-entry ID.desktop | --status | --recover | --quarantine --confirm]");
        puts(tr("Opening a backup previews changes without applying them.").c_str());
        puts(tr("Quarantine archives a corrupt journal without restoring settings.").c_str());
        return argc == 2 && !strcmp(argv[1], "--help") ? 0 : 2;
    }

    if (session_system_only() && action != Action::Status) {
        puts(tr(SettingsJournal::SystemOnly).c_str());
        return 1;
    }
    SettingsJournal::Report report;
    auto result = SettingsJournal().inspect(action, report);
    puts(tr(SettingsJournal::message(report.state)).c_str());
    bool conflict = false;
    for (int i = 0; i < SETTINGS_RECORDS; ++i) {
        if (report.paths[i].empty()) continue;
        printf("  %s: %s\n", console_path(report.paths[i]).c_str(), tr(file_status(report.files[i])).c_str());
        conflict |= report.files[i] == SETTINGS_CHANGED;
    }
    if (!report.location.empty()) printf("%s: %s\n", tr("Archive directory").c_str(), console_path(report.location).c_str());
    if (result != report.state) puts(tr(SettingsJournal::message(result)).c_str());
    if (result == SETTINGS_INVALID) {
        puts(tr("Quarantine archives a corrupt journal without restoring settings.").c_str());
        puts("szpontsettings --quarantine --confirm");
    }
    if (action == Action::Quarantine) return result == SETTINGS_QUARANTINED ? 0 : 1;
    if (result == SETTINGS_CONFLICT || (action == Action::Status && conflict)) return 3;
    return result == SETTINGS_OK || result == SETTINGS_ROLLED_BACK ? 0 : 1;
}

} // namespace

int main(int argc, char **argv) {
    StartupRepair repair;
    std::string document;
    bool preview = argc == 4 && !strcmp(argv[1], WallpaperHandoff::option);
    std::string png;
    if (preview) {
        if (!WallpaperHandoff::receive(argv[2], argv[3], png)) png.clear();
    } else if (argc > 1 && !strcmp(argv[1], StartupRepair::option)) {
        if (!repair.parse(argc, argv)) return settings_console(argc, argv);
    } else if (argc == 2 && *argv[1] && *argv[1] != '-') document = argv[1];
    else if (argc > 1) return settings_console(argc, argv);
    SettingsJournal startup;
    bool ready = (!preview || !png.empty()) && startup.begin(true, ProfileIO::profile_directory(), XdgRegistry::defaults_path());
    Application app(argc, argv);
    if (!X11Backend::instance().display()) return 1;
    WallpaperSource proposal;
    if (ready && preview && SettingsTransfer::Wallpaper::decode(png, &proposal.embedded, X11Backend::instance().screen_size())) {
        proposal.selected.st_size = png.size();
        proposal.choose_destination(0x89);
    }
    bool invalid = preview && (png.empty() || (ready && proposal.destination.empty()));
    std::string().swap(png);
    if (!ready || invalid) {
        startup.release();
        polish_ui = uses_polish(session_settings(!session_system_only()));
        auto error = std::make_shared<SzpontUI::Window>(Size{ui_px(730), ui_px(100)}, tr("System Settings"));
        error->set_app_id("szpontsettings");
        error->set_root_widget(std::make_shared<Label>(tr(invalid ? "Invalid or changed image" : startup.error)));
        error->show();
        return app.exec();
    }
    auto window = std::make_shared<SzpontUI::Window>(Size{ui_px(860), ui_px(600)}, "System Settings");
    window->set_app_id("szpontsettings");
    auto root = std::make_shared<SettingsCenter>(*window, startup, preview ? &proposal : nullptr, std::move(repair));
    proposal = {};
    startup.release();
    window->set_root_widget(root);
    if (!document.empty()) root->open_backup(document);
    auto stats_timer = app.set_interval(2000, [root]() { root->refresh_live_stats(); });
    window->show();
    window->focus_next();
    int result = app.exec();
    app.cancel_timer(stats_timer);
    X11Backend::instance().on_display_reply = {};
    X11Backend::instance().on_display_change = {};
    return result;
}
