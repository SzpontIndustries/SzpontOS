#include "TerminalTabs.hpp"
#include "DocumentSetImport.hpp"
#include "DocumentQueue.hpp"
#include "../lib/libszpontterminal/src/ExportRecovery.hpp"
#include "../szpontdesktop/include/DocumentLaunch.hpp"
#include "../szpontdesktop/src/OpenPositionBatch.hpp"
#include "../szpontdesktop/include/NanoCompletion.hpp"
#include <sys/wait.h>
#include "SessionRestoreJournal.hpp"
#include <SzpontTerminal/TerminalControls.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontUI/Widgets/FileSelection.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/Core/String.hpp>
#include <X11/keysym.h>
#include <X11/Xlib.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

namespace SzponTerm {
using namespace SzpontUI;
using SzpontUI::Window;
using namespace SzpontTerminal;

class TerminalDialog final : public DialogPanel {
public:
    void present(PromptText title, PromptText detail, PromptText action,
                 std::function<void()> accept, PromptText alternative = {},
                 std::function<void()> other = {}) {
        title_ = std::move(title);
        detail_ = std::move(detail);
        action_ = std::move(action);
        alternative_ = std::move(alternative);
        DialogPanel::present(title_.text(), detail_.text(), action_.text(), std::move(accept),
                             alternative_.text(), std::move(other));
        refresh_labels();
    }

    void refresh_labels() {
        if (is_visible())
            set_labels(title_.text(), detail_.text(), action_.text(), alternative_.text(), tr("Cancel"));
    }

private:
    PromptText title_, detail_, action_, alternative_;
};

namespace {
constexpr size_t max_directory = 255; // TerminalSession's cwd buffer includes the NUL.

// FilePicker keys saved drafts by the original caption. Supply a stable ID,
// then translate terminal-specific titles after the picker's own refresh.
std::shared_ptr<FilePicker> terminal_picker(const char *title, bool save, const std::string &path,
                                            Window *parent, std::vector<FilePicker::Filter> filters = {}) {
    auto picker = std::make_shared<FilePicker>(title, save, path, parent, std::move(filters));
    picker->set_title(tr(title));
    auto connection = std::make_shared<RegionSubscription>(
        [weak = std::weak_ptr<FilePicker>(picker), caption = msg(title)](const auto &region) {
            if (!region || region != ThemeManager::instance().region()) return;
            if (auto window = weak.lock()) window->set_title(caption.text());
        });
    // Destroying a parent or replacing a picker need not emit on_close.
    picker->on_close.connect([connection] { connection->disconnect(); });
    return picker;
}

std::string home_directory() {
    const char *home = getenv("HOME");
    return home && *home == '/' && std::strlen(home) <= max_directory ? home : "/";
}

enum class Location { Ready, Missing, Replaced, Inaccessible };

Location check_directory(SessionDirectory &dir) {
    auto failure = [] {
        if (errno == ENOENT) return Location::Missing;
        if (errno == ENOTDIR) return Location::Replaced;
        return Location::Inaccessible;
    };
    struct stat st{};
    if (stat(dir.path.c_str(), &st)) return failure();
    if (!S_ISDIR(st.st_mode)) return Location::Replaced;
    if (access(dir.path.c_str(), X_OK)) return failure();
    int fd = open(dir.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return failure();
    file_version_t current{};
    bool known = !fversion(fd, &current) && current.filesystem && current.generation;
    close(fd);
    if (!known) return Location::Inaccessible;
    // Directory contents may change without replacing the directory itself.
    const auto &saved = dir.identity;
    if (saved.filesystem && (saved.filesystem != current.filesystem || saved.inode != current.inode ||
                             saved.generation != current.generation)) return Location::Replaced;
    dir.identity = current;
    return Location::Ready;
}

std::string prepare_directory(SessionDirectory &dir) {
    if (!dir.identity.filesystem) {
        char resolved[PATH_MAX];
        if (dir.path.empty() || dir.path.find('\0') != std::string::npos) return "Invalid directory";
        if (!realpath(dir.path.c_str(), resolved)) return strerror(errno);
        dir.path = resolved;
    }
    if (dir.path.size() > max_directory) return "Directory path too long";
    switch (check_directory(dir)) {
    case Location::Ready: return {};
    case Location::Missing: return "Directory missing";
    case Location::Replaced: return "Directory replaced or not a directory";
    default: return "Directory inaccessible";
    }
}

enum class ProfileKind { Automatic, Sets, History, Restore, Documents };

std::string session_path(ProfileKind kind) {
    const char *state = getenv("XDG_STATE_HOME");
    const char *home = getenv("HOME");
    std::string dir;
    if (state && *state == '/') dir = state;
    else if (home && *home == '/') dir = std::string(home) + "/.local/state";
    else return {};
    dir += "/szponterm-" + std::to_string(geteuid());
    struct stat st{};
    if (dir.size() + 24 >= 256 || !ProfileIO::make_directory(dir) || lstat(dir.c_str(), &st) ||
        !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) return {};
    if (kind == ProfileKind::Restore) return dir + "/restore";
    if (kind == ProfileKind::Documents) return dir + "/documents";
    return dir + (kind == ProfileKind::History ? "/history" : kind == ProfileKind::Sets ? "/sets" : "/session");
}

// SZT2 adds three little-endian u64s after each NUL-terminated SZT1 path.
constexpr size_t identity_bytes = 3 * 8;
constexpr size_t max_profile = 5 + max_tabs * (max_directory + identity_bytes + max_name + 22 + 2 * max_depth);

// Require complete, ordered binary trees and exactly one selection per tab.
bool valid_slots(const WindowLayout &layout) {
    size_t i = 0;
    while (i < layout.dirs.size()) if (!valid_tab_slots(layout.dirs, i)) return false;
    return layout.dirs.empty() || (layout.active < i && layout.dirs[layout.active].slot.focused);
}

// Collapse unary branches after closing or omitting leaves of one tab.
void prune_slots(std::vector<PaneSlot *> slots, size_t preferred = 0) {
    if (slots.empty()) return;
    std::vector<std::string> paths;
    for (auto *slot : slots) paths.push_back(slot->path);
    size_t focus = std::min(preferred, slots.size() - 1);
    for (size_t i = 0; i < slots.size(); ++i) {
        if (slots[i]->focused) focus = i;
        slots[i]->focused = false;
        auto &path = slots[i]->path;
        path.clear();
        for (size_t d = 0; d < paths[i].size(); d += 2) {
            for (const auto &other : paths) {
                if (other.size() > d && !other.compare(0, d, paths[i], 0, d) && other[d] != paths[i][d]) {
                    path.append(paths[i], d, 2);
                    break;
                }
            }
        }
    }
    slots[focus]->focused = true;
}

bool read_snapshot(const std::string &path, file_version_t &version, std::string &data, size_t limit,
                   bool private_file) {
    version = {};
    if (path.empty()) return false;
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return private_file && errno == ENOENT;
    struct stat st{};
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && size_t(st.st_size) <= limit &&
              (!private_file || (st.st_uid == geteuid() && !(st.st_mode & 077))) &&
              !fversion(fd, &version) && version.filesystem && version.generation;
    while (ok) {
        char buf[1024];
        auto n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (!n) break;
        if (n < 0 || data.size() + n > limit) ok = false;
        else data.append(buf, n);
    }
    file_version_t after{};
    ok = ok && data.size() == size_t(st.st_size) && !fversion(fd, &after) &&
         !std::memcmp(&after, &version, sizeof(version));
    close(fd);
    return ok;
}

bool read_private(const std::string &path, file_version_t &version, std::string &data, size_t limit) {
    return read_snapshot(path, version, data, limit, true);
}

bool decode_layout(const std::string &data, std::vector<WindowLayout> &layouts) {
    bool legacy = !data.compare(0, 4, "SZT1");
    bool split = !data.compare(0, 4, "SZT5");
    bool named = split || !data.compare(0, 4, "SZT4");
    bool grouped = named || !data.compare(0, 4, "SZT3");
    if (data.size() < 5 || (!legacy && !grouped && data.compare(0, 4, "SZT2"))) return false;
    size_t pos = 4, total = 0;
    std::set<uint64_t> ids;
    auto read_id = [&](uint64_t &id) {
        if (data.size() - pos < 8) return false;
        for (unsigned shift = 0; shift < 64; shift += 8)
            id |= uint64_t(static_cast<unsigned char>(data[pos++])) << shift;
        return id && ids.insert(id).second;
    };
    size_t windows = grouped ? static_cast<unsigned char>(data[pos++]) : 1;
    for (size_t w = 0; w < windows; ++w) {
        if (data.size() - pos < 2) return false;
        size_t count = static_cast<unsigned char>(data[pos++]);
        size_t active = static_cast<unsigned char>(data[pos++]);
        if (!count) return !grouped && !active && pos == data.size();
        total += count;
        if (total > max_tabs || active >= count) return false;
        layouts.push_back({{}, active});
        if (named && !read_id(layouts.back().id)) return false;
        auto &dirs = layouts.back().dirs;
        for (size_t i = 0; i < count; ++i) {
            auto end = data.find('\0', pos);
            if (end == std::string::npos || end - pos > max_directory || data[pos] != '/') return false;
            SessionDirectory dir{data.substr(pos, end - pos)};
            pos = end + 1;
            if (!legacy) {
                if (data.size() - pos < identity_bytes) return false;
                auto &id = dir.identity;
                for (auto field : {&id.filesystem, &id.inode, &id.generation})
                    for (unsigned shift = 0; shift < 64; shift += 8)
                        *field |= static_cast<unsigned long>(static_cast<unsigned char>(data[pos++])) << shift;
                if (!id.filesystem || !id.generation) return false;
            }
            if (named) {
                if (!read_id(dir.id) || pos == data.size()) return false;
                size_t length = static_cast<unsigned char>(data[pos++]);
                if (length > data.size() - pos) return false;
                dir.name = data.substr(pos, length);
                if (!valid_name(dir.name)) return false;
                pos += length;
            }
            if (split && !read_slot(data, pos, dir.slot)) return false;
            dirs.push_back(std::move(dir));
        }
        if (!valid_slots(layouts.back())) return false;
    }
    return pos == data.size();
}

using Layouts = std::vector<WindowLayout>;
using Id = uint64_t;

bool under_prefix(const std::string &path, const std::string &prefix) {
    return !prefix.empty() && !path.compare(0, prefix.size(), prefix) &&
           (prefix == "/" || path.size() == prefix.size() || path[prefix.size()] == '/');
}

bool clean_path(const std::string &path, bool literal = false) {
    if (path.empty() || path.front() != '/' || path.size() > max_directory ||
        !Utf8::valid(path) || (!literal && !valid_name(path))) return false;
    if (path == "/") return true;
    auto terminated = path + '/';
    return terminated.find("//") == std::string::npos && terminated.find("/./") == std::string::npos &&
           terminated.find("/../") == std::string::npos;
}

// Escape for list rows only; the NUL records and PTY paths stay byte-for-byte intact.
std::string folder_label(const std::string &path) {
    if (!Utf8::valid(path)) return tr("[Invalid UTF-8]");
    std::string text;
    for (unsigned char c : path) {
        if (c == '\\') text += "\\\\";
        else if (c == '\n') text += "\\n";
        else if (c == '\t') text += "\\t";
        else if (c < 32 || c == 127) {
            constexpr char hex[] = "0123456789abcdef";
            text += "\\x";
            text += hex[c >> 4];
            text += hex[c & 15];
        } else text += c;
    }
    return text;
}

// Coordinates refer to an immutable decoded layout, including legacy layouts
// without IDs and multiple tabs that used the same working directory.
struct DirectoryRepair {
    size_t window, tab;
    std::string reason;
    SessionDirectory target{};
    std::string error{};
    bool selected{};
    bool equivalent{}, duplicate{};
    std::string failure{};
};

struct RestorePlan {
    Layouts windows;
    std::vector<DirectoryRepair> repairs;
    std::string prefix, base;
    bool approved{};
    bool joining{};
    TerminalProfile profile;
    std::vector<size_t> launch_rows;

    void inspect(const Layouts &original, bool all_panes = false) {
        windows = original;
        for (size_t w = 0; w < windows.size(); ++w) {
            for (size_t t = 0; t < windows[w].dirs.size(); ++t) {
                auto &dir = windows[w].dirs[t];
                auto error = prepare_directory(dir);
                if (error.empty()) {
                    if (joining || all_panes) repairs.push_back({w, t, "Available", dir, {}, true});
                    continue;
                }
                dir = original[w].dirs[t];
                dir.failed = true;
                repairs.push_back({w, t, error, {}, joining || all_panes ? error : std::string{}});
                if (!clean_path(dir.path)) continue;
                if (prefix.empty()) prefix = dir.path;
                while (!under_prefix(dir.path, prefix))
                    prefix.resize(std::max<size_t>(1, prefix.rfind('/')));
            }
        }
    }

    void preview(const SessionDirectory &root, bool unavailable_only = false) {
        base = root.path;
        for (auto &row : repairs) {
            if ((joining || unavailable_only) && row.error.empty()) continue;
            const auto &path = windows[row.window].dirs[row.tab].path;
            row.selected = false;
            row.target = {};
            if (!clean_path(path) || !under_prefix(path, prefix)) {
                row.error = "Outside prefix";
                continue;
            }
            auto suffix = path.substr(prefix.size());
            if (prefix == "/" && !suffix.empty()) suffix.insert(0, "/");
            row.target.path = base == "/" && !suffix.empty() ? suffix : base + suffix;
            row.error = prepare_directory(row.target);
            if (row.error.empty() && (!clean_path(row.target.path) || !under_prefix(row.target.path, base)))
                row.error = "Outside new base";
            row.selected = row.error.empty();
            if (unavailable_only && row.selected) row.reason = "Mapped";
        }
    }

    void approve() {
        for (auto &row : repairs) {
            if (!row.selected) continue;
            auto &dir = windows[row.window].dirs[row.tab];
            dir.path = row.target.path;
            dir.identity = row.target.identity;
            dir.failed = false;
        }
        approved = true;
    }
};

bool read_session(file_version_t &version, Layouts &layouts) {
    std::string data;
    return read_private(session_path(ProfileKind::Automatic), version, data, max_profile) &&
           (!version.filesystem || decode_layout(data, layouts));
}

constexpr size_t max_sets = 32;
constexpr size_t max_versions = 16;
constexpr size_t max_catalog = 71 + max_sets * (max_profile + 69) + max_versions * (max_profile + 70);
bool valid_set(const std::string &name) {
    return !name.empty() && name.size() <= 64 && name.front() != ' ' && name.back() != ' ' && valid_name(name);
}

// The original session remains the automatic (empty-name) startup choice.
// SZS1 stores a NUL-terminated startup name, then name/LE32 length/SZT4 or SZT5
// records. SZS2 inserts two byte counts after startup and appends oldest-first
// history records prefixed by D (delete), I (import) or S (save).
struct Catalog {
    struct Revision {
        char reason;
        std::string name, payload;
    };
    std::string startup;
    std::map<std::string, std::string> sets;
    std::vector<Revision> history;

    void archive(const std::string &key, char reason) {
        if (history.size() == max_versions) history.erase(history.begin());
        history.push_back({reason, key, sets.at(key)});
    }

    bool read(file_version_t &version) {
        std::string data;
        if (!read_private(session_path(ProfileKind::Sets), version, data, max_catalog)) return false;
        if (!version.filesystem) return true;
        return decode(data);
    }

    bool decode(const std::string &data) {
        bool legacy = !data.compare(0, 4, "SZS1");
        if (!legacy && data.compare(0, 4, "SZS2")) return false;
        size_t pos = 4;
        auto name = [&](std::string &out) {
            auto end = data.find('\0', pos);
            if (end == std::string::npos || end - pos > 64) return false;
            out = data.substr(pos, end - pos);
            pos = end + 1;
            return true;
        };
        if (!name(startup)) return false;
        size_t live = max_sets, archived = 0;
        if (!legacy) {
            if (data.size() - pos < 2) return false;
            live = uint8_t(data[pos++]);
            archived = uint8_t(data[pos++]);
            if (live > max_sets || archived > max_versions) return false;
        }
        while (pos < data.size()) {
            char reason = 0;
            if (sets.size() == live) {
                if (history.size() >= archived) return false;
                reason = data[pos++];
                if (reason != 'D' && reason != 'I' && reason != 'S') return false;
            }
            std::string key;
            if (!name(key) || !valid_set(key) || data.size() - pos < 4) return false;
            size_t length = 0;
            for (unsigned shift = 0; shift < 32; shift += 8)
                length |= size_t(static_cast<unsigned char>(data[pos++])) << shift;
            if (length > max_profile || length > data.size() - pos) return false;
            auto payload = data.substr(pos, length);
            Layouts check;
            if ((payload.compare(0, 4, "SZT4") && payload.compare(0, 4, "SZT5")) || !decode_layout(payload, check) || check.empty()) return false;
            if (reason) history.push_back({reason, key, std::move(payload)});
            else if (!sets.emplace(key, std::move(payload)).second) return false;
            pos += length;
        }
        return (legacy || (sets.size() == live && history.size() == archived)) && (startup.empty() || sets.count(startup));
    }

    std::string encode() const {
        std::string data = "SZS2" + startup + '\0';
        data.push_back(static_cast<char>(sets.size()));
        data.push_back(static_cast<char>(history.size()));
        auto record = [&](const std::string &name, const std::string &payload) {
            data.append(name).push_back('\0');
            for (unsigned shift = 0; shift < 32; shift += 8)
                data.push_back(static_cast<char>(payload.size() >> shift));
            data.append(payload);
        };
        for (auto &[name, payload] : sets) record(name, payload);
        for (auto &revision : history) {
            data.push_back(revision.reason);
            record(revision.name, revision.payload);
        }
        return data;
    }

    std::string payload(const std::string &key) const {
        auto it = sets.find(key);
        return it == sets.end() ? std::string{} : it->second;
    }
};

bool same_version(const file_version_t &a, const file_version_t &b) {
    return !std::memcmp(&a, &b, sizeof(a));
}

bool same_location(const SessionDirectory &a, const SessionDirectory &b) {
    return a.path == b.path && a.identity.filesystem == b.identity.filesystem &&
        a.identity.inode == b.identity.inode && a.identity.generation == b.identity.generation;
}

// Index globally: detaching a tab changes its parent, not its identity.
struct LayoutIndex {
    struct Slot {
        Id parent;
        size_t position;
        const SessionDirectory *tab; // null for windows
    };
    std::map<Id, Slot> slots;
    std::map<Id, Id> active;

    explicit LayoutIndex(const Layouts &layouts) {
        for (size_t w = 0; w < layouts.size(); ++w) {
            const auto &window = layouts[w];
            slots[window.id] = {0, w, nullptr};
            active[window.id] = window.dirs[window.active].id;
            for (size_t i = 0; i < window.dirs.size(); ++i)
                slots[window.dirs[i].id] = {window.id, i, &window.dirs[i]};
        }
    }

    Id selection(Id window) const {
        auto it = active.find(window);
        return it == active.end() ? 0 : it->second;
    }

    // Zero means this branch has no ordering constraint for the pair.
    int relation(Id parent, Id a, Id b) const {
        auto x = slots.find(a), y = slots.find(b);
        if (x == slots.end() || y == slots.end() || x->second.parent != parent ||
            y->second.parent != parent) return 0;
        return x->second.position < y->second.position ? -1 : 1;
    }
};

// Only IDs and unmodified values cross the worker boundary. In particular a
// user can name a tab "Closed" or "(automatic)" without it being translated.
struct SessionConflict {
    const char *reason{};
    std::optional<Id> slot{};
    bool decision{};
    std::string local{}, disk{};

    bool empty() const { return !reason; }
    PromptText title() const {
        PromptText text = msg(reason);
        if (slot) text = text + (decision ? " #" + std::to_string(*slot) : " (#" + std::to_string(*slot) + ")");
        return text;
    }
    PromptText detail() const {
        auto describe = [this](const std::string &value) -> PromptText {
            if (std::string_view(reason) == "Closed vs edited tab")
                return value.empty() ? msg("Closed") : msg("Keep ") + value;
            if (value.empty() && std::string_view(reason) == "Tab name") return msg("(automatic)");
            return value;
        };
        return msg("Local: ") + describe(local) + "\n" + msg("Disk: ") + describe(disk);
    }
};

struct LayoutMerge {
    LayoutIndex base, local, disk;
    const std::vector<bool> &choices;
    size_t choice{};
    SessionConflict conflict;
    LayoutMerge(const Layouts &b, const Layouts &l, const Layouts &d, const std::vector<bool> &answers)
        : base(b), local(l), disk(d), choices(answers) {}

    bool choose_disk(Id id, const char *field, const std::string &mine, const std::string &theirs) {
        if (choice < choices.size()) return choices[choice++];
        conflict = {field, id, true, mine, theirs};
        return false;
    }

    bool reject(const char *reason, Id id) {
        conflict = {reason, id};
        return false;
    }

    // Merge pairwise changes, then topologically sort. Independent insertions
    // in one gap are tied by ID; incompatible moves can form a cycle.
    bool order(Id parent, std::vector<Id> &ids) {
        std::map<Id, std::vector<Id>> edges;
        std::map<Id, size_t> incoming;
        for (Id a : ids) for (Id b : ids) {
            if (a >= b) continue;
            int l = local.relation(parent, a, b), d = disk.relation(parent, a, b);
            int old = base.relation(parent, a, b);
            if (l && d && l != d && !old) return reject("Conflicting placement", a);
            int direction = !l || (d && l == old) ? d : l;
            if (!direction) continue;
            Id first = direction < 0 ? a : b, last = direction < 0 ? b : a;
            edges[first].push_back(last);
            ++incoming[last];
        }
        std::set<Id> ready;
        for (Id id : ids) if (!incoming[id]) ready.insert(id);
        for (auto &id : ids) {
            if (ready.empty()) return reject("Incompatible ordering", parent ? parent : id);
            id = *ready.begin();
            ready.erase(ready.begin());
            for (Id next : edges[id]) if (!--incoming[next]) ready.insert(next);
        }
        return true;
    }

    bool merge(Layouts &out) {
        std::set<Id> ids;
        for (auto *index : {&base, &local, &disk})
            for (auto &entry : index->slots) ids.insert(entry.first);
        if (ids.count(0)) return reject("Legacy layout lacks stable IDs", 0);
        std::map<Id, SessionDirectory> tabs;
        std::map<Id, std::vector<Id>> groups;
        for (Id id : ids) {
            auto lookup = [id](const LayoutIndex &index) -> const LayoutIndex::Slot * {
                auto it = index.slots.find(id);
                return it == index.slots.end() ? nullptr : &it->second;
            };
            auto b = lookup(base), l = lookup(local), d = lookup(disk);
            if ((!b && l && d) || (b && ((l && bool(l->tab) != bool(b->tab)) ||
                                         (d && bool(d->tab) != bool(b->tab)))))
                return reject("Session ID collision", id);
            if (!l && !d) continue;
            auto surviving = l ? l : d;
            if (!surviving->tab) continue;
            if (b && (!l || !d)) {
                auto &branch = l ? local : disk;
                bool edited = b->parent != surviving->parent || b->tab->name != surviving->tab->name ||
                    b->tab->slot != surviving->tab->slot || !same_location(*b->tab, *surviving->tab);
                for (auto &entry : base.slots) {
                    int before = base.relation(b->parent, id, entry.first);
                    if (before && branch.relation(b->parent, id, entry.first) == -before) edited = true;
                }
                if (!edited) continue;
                auto &tab = *surviving->tab;
                const auto &label = tab.name.empty() ? tab.path : tab.name;
                bool use_disk = choose_disk(id, "Closed vs edited tab", l ? label : "", d ? label : "");
                if (!conflict.empty()) return false;
                if (use_disk == bool(d)) {
                    tabs[id] = tab;
                    groups[surviving->parent].push_back(id);
                }
                continue;
            }
            auto &tab = tabs[id] = *surviving->tab;
            Id parent = surviving->parent;
            if (b) {
                if (l->parent != d->parent && l->parent != b->parent && d->parent != b->parent)
                    return reject("Tab moved to different windows", id);
                if (l->parent == b->parent) parent = d->parent;
                if (l->tab->slot == b->tab->slot) tab.slot = d->tab->slot;
                else if (d->tab->slot != b->tab->slot && d->tab->slot != l->tab->slot)
                    return reject("Conflicting pane layout", id);
                if (!same_location(*l->tab, *d->tab) && !same_location(*d->tab, *b->tab)) {
                    if (same_location(*l->tab, *b->tab) ||
                        choose_disk(id, "Directory", l->tab->path, d->tab->path)) {
                        tab.path = d->tab->path;
                        tab.identity = d->tab->identity;
                    }
                    if (!conflict.empty()) return false;
                }
                if (l->tab->name != d->tab->name && d->tab->name != b->tab->name) {
                    if (l->tab->name == b->tab->name || choose_disk(id, "Tab name",
                        l->tab->name, d->tab->name)) tab.name = d->tab->name;
                    if (!conflict.empty()) return false;
                }
            }
            groups[parent].push_back(id);
        }
        if (tabs.size() > max_tabs) return reject("Merged layout exceeds 128 tabs", tabs.size());
        if (tabs.empty()) return reject("No common surviving tabs", 0);
        std::vector<Id> windows;
        for (auto &entry : groups) windows.push_back(entry.first);
        if (!order(0, windows)) return false;
        for (Id window : windows) {
            auto &members = groups[window];
            if (!order(window, members)) return false;
            Id old = base.selection(window), l = local.selection(window), d = disk.selection(window);
            // Concurrent opens both select their new tab. Prefer the local
            // selection when both changed, falling back to a surviving tab.
            Id selected = l == old ? d : l;
            auto contains = [&](Id id) { return std::find(members.begin(), members.end(), id) != members.end(); };
            if (l != d && l != old && d != old && contains(old) && contains(l) && contains(d) &&
                base.slots.count(l) && base.slots.count(d)) {
                auto label = [&](Id id) {
                    auto &tab = tabs.at(id);
                    return tab.name.empty() ? tab.path : tab.name;
                };
                if (choose_disk(window, "Active tab", label(l), label(d))) selected = d;
                if (!conflict.empty()) return false;
            }
            if (!contains(selected)) selected = contains(l) ? l : d;
            WindowLayout layout{{}, 0, window};
            for (Id id : members) {
                if (id == selected) layout.active = layout.dirs.size();
                layout.dirs.push_back(std::move(tabs.at(id)));
            }
            if (!valid_slots(layout)) return reject("Incompatible pane layout", window);
            out.push_back(std::move(layout));
        }
        return true;
    }
};

enum class Publication { Failed, Conflict, Unknown, Unsynced, Saved };

bool encode_layout(Layouts &layouts, std::string &data) {
    if (layouts.size() > max_tabs) return false;
    // SZT4 extends each SZT3 count/selection with a LE64 window ID and
    // each path/identity with a LE64 tab ID, byte length and UTF-8 name.
    // SZT5 adds a length/focus byte and a bounded split path per PTY.
    for (const auto &layout : layouts) if (!valid_slots(layout)) return false;
    data = "SZT5";
    std::set<uint64_t> ids;
    auto write_id = [&](uint64_t id) {
        if (!id || !ids.insert(id).second) return false;
        for (unsigned shift = 0; shift < 64; shift += 8)
            data.push_back(static_cast<char>(id >> shift));
        return true;
    };
    data.push_back(static_cast<char>(layouts.size()));
    size_t total = 0;
    for (auto &[dirs, active, window_id, order] : layouts) {
        total += dirs.size();
        if (total > max_tabs || active >= dirs.size()) return false;
        data.push_back(static_cast<char>(dirs.size()));
        data.push_back(static_cast<char>(active));
        if (!write_id(window_id)) return false;
        for (auto &dir : dirs) {
            if (dir.path.empty() || dir.path.front() != '/' || dir.path.size() > max_directory ||
                dir.path.find('\0') != std::string::npos ||
                (!dir.identity.filesystem && check_directory(dir) != Location::Ready))
                return false;
            data.append(dir.path).push_back('\0');
            const auto &id = dir.identity;
            for (auto field : {id.filesystem, id.inode, id.generation})
                for (unsigned shift = 0; shift < 64; shift += 8)
                    data.push_back(static_cast<char>(field >> shift));
            if (!write_id(dir.id) || !valid_name(dir.name)) return false;
            data.push_back(static_cast<char>(dir.name.size()));
            data.append(dir.name);
            write_slot(data, dir.slot);
        }
    }
    return data.size() <= max_profile;
}

bool version_at(const std::string &path, file_version_t &current) {
    if (path.empty()) return false;
    if (!szpont_lversion(path.c_str(), &current)) return true;
    current = {};
    return errno == ENOENT;
}

// Only the directory identity survives our own creates and renames. For each
// mutation also bind its current revision and the namespace epoch in the kernel.
struct Profile {
    ProfileKind kind;
    std::string path, parent, journal;
    file_version_t directory{};

    explicit Profile(ProfileKind type) : Profile(type, session_path(type)) {}
    Profile(ProfileKind type, std::string file) : kind(type), path(std::move(file)),
        parent(path.substr(0, std::max<size_t>(1, path.rfind('/')))), journal(path + ".pending") {}

    bool pin() {
        file_version_t now{};
        if (path.empty() || szpont_lversion(parent.c_str(), &now) || !now.filesystem || !now.generation) return false;
        now.changes = 0;
        if (directory.filesystem && !same_version(directory, now)) return false;
        directory = now;
        return true;
    }

    bool change(const std::string &from, const char *to, const file_version_t &source,
                const file_version_t *dest = nullptr, const file_version_t *intent = nullptr,
                const file_version_t *base = nullptr) const {
        for (int attempt = 0; attempt < 3; ++attempt) {
            auto epoch = szpont_tree_epoch();
            file_version_t dir{}, record{};
            if (!epoch || szpont_lversion(parent.c_str(), &dir) || dir.filesystem != directory.filesystem ||
                dir.inode != directory.inode || dir.generation != directory.generation) return false;
            if (intent && (!version_at(journal, record) || !same_version(record, *intent))) return false;
            // Bind the history read/modify/write to the same namespace epoch
            // as journal installation, including when the profile was absent.
            if (base) {
                if (!version_at(path, record)) return false;
                if (!same_version(record, *base)) {
                    errno = EAGAIN;
                    return false;
                }
            }
            if (!szpont_publish_sibling(from.c_str(), to, &source, dest, &dir, epoch)) return true;
            if (errno != EAGAIN) break;
        }
        return false;
    }

    size_t limit() const {
        if (kind == ProfileKind::History) return ClosedTabHistory::limit;
        return kind == ProfileKind::Sets ? max_catalog : max_profile;
    }
    const char *tag() const {
        if (kind == ProfileKind::History) return "SZJ1H";
        return kind == ProfileKind::Sets ? "SZJ1C" : "SZJ1A";
    }
};

bool stage_file(const Profile &profile, std::string &temp, const std::string &data, file_version_t &staged) {
    int fd = mkstemp(temp.data());
    if (fd < 0) return false;
    size_t offset = 0;
    while (offset < data.size()) {
        auto n = write(fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (!n) errno = EIO;
        if (n <= 0) break;
        offset += n;
    }
    int failure = offset == data.size() ? 0 : (errno ? errno : EIO);
    bool known = !fversion(fd, &staged);
    if (!failure && (!known || fsync(fd))) failure = errno;
    if (close(fd) && !failure) failure = errno;
    if (failure && known) profile.change(temp, nullptr, staged);
    if (failure) errno = failure;
    return !failure;
}

// SZJ1: profile tag, six mkstemp characters, three LE64 version tuples,
// exact profile bytes and a checksum covering the header as well as the data.
uint64_t checksum(const std::string &bytes) {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : bytes) hash = (hash ^ c) * 1099511628211ULL;
    return hash;
}

#include "SessionTransfer.hpp"
#include "SessionMerge.hpp"

struct Intent {
    static constexpr size_t overhead = 5 + 6 + 3 * 32 + 8;
    std::string temp, data;
    file_version_t base{}, staged{};

    std::string encode(const Profile &profile) const {
        std::string bytes = profile.tag();
        bytes.append(temp, temp.size() - 6, 6);
        auto put = [&](uint64_t value) {
            for (unsigned shift = 0; shift < 64; shift += 8) bytes.push_back(char(value >> shift));
        };
        for (auto v : {profile.directory, base, staged})
            for (auto field : {v.filesystem, v.inode, v.generation, v.changes}) put(field);
        bytes += data;
        put(checksum(bytes));
        return bytes;
    }

    bool decode(const Profile &profile, std::string &bytes) {
        if (bytes.size() < overhead || bytes.compare(0, 5, profile.tag())) return false;
        auto suffix = bytes.substr(5, 6);
        if (suffix.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            return false;
        temp = profile.path + "." + suffix;
        size_t pos = bytes.size() - 8;
        auto get = [&] {
            uint64_t value = 0;
            for (unsigned shift = 0; shift < 64; shift += 8)
                value |= uint64_t(static_cast<unsigned char>(bytes[pos++])) << shift;
            return value;
        };
        auto expected = get();
        bytes.resize(bytes.size() - 8);
        if (checksum(bytes) != expected) return false;
        pos = 11;
        file_version_t directory{};
        for (auto v : {&directory, &base, &staged}) *v = {get(), get(), get(), get()};
        if (!same_version(directory, profile.directory) || staged.filesystem != directory.filesystem ||
            !staged.generation || (base.filesystem ? base.filesystem != directory.filesystem || !base.generation
                                                  : !same_version(base, {}))) return false;
        data = bytes.substr(pos);
        if (data.size() > profile.limit()) return false;
        if (profile.kind == ProfileKind::History) return ClosedTabHistory{}.decode(data);
        if (profile.kind == ProfileKind::Sets) return Catalog{}.decode(data);
        Layouts check;
        return (!data.compare(0, 4, "SZT4") || !data.compare(0, 4, "SZT5")) && decode_layout(data, check);
    }
};

bool matches_file(const Profile &profile, const std::string &path, const Intent &intent) {
    file_version_t version{};
    std::string bytes;
    return read_private(path, version, bytes, profile.limit()) &&
           same_version(version, intent.staged) && bytes == intent.data;
}

// Concurrent readers may help complete the same transaction. Never infer
// ownership from a filename, or replay over anything except the recorded base.
bool recover_profile(Profile &profile) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::string bytes;
        file_version_t record{}, current{}, temp{};
        if (!profile.pin() || !read_private(profile.journal, record, bytes, profile.limit() + Intent::overhead)) return false;
        if (!record.filesystem) return true;
        Intent intent;
        if (!intent.decode(profile, bytes) || !version_at(profile.path, current)) return false;
        if (same_version(current, intent.base)) {
            if (!version_at(intent.temp, temp)) return false;
            if (same_version(temp, intent.staged)) {
                if (!matches_file(profile, intent.temp, intent)) continue;
                if (!sync_parent_directory(profile.path)) return false;
                // Even a failed rename may have committed. Inspect both names again.
                profile.change(intent.temp, profile.path.c_str(), intent.staged,
                               current.filesystem ? &current : nullptr, &record);
                continue;
            }
            // Missing/reused staging name: keep the original profile intact.
        } else if (same_version(current, intent.staged) && !matches_file(profile, profile.path, intent)) {
            continue;
        }
        // A different generation supersedes this transaction. Only retire the
        // exact journal we read, after the winning directory entry is durable.
        if (!sync_parent_directory(profile.path) || !profile.pin()) return false;
        file_version_t confirmed{};
        if (!version_at(profile.path, confirmed)) return false;
        if (!same_version(confirmed, current)) continue;
        if (!same_version(current, intent.base) && !same_version(current, intent.staged) &&
            matches_file(profile, intent.temp, intent))
            profile.change(intent.temp, nullptr, intent.staged, nullptr, &record);
        if (profile.change(profile.journal, nullptr, record)) return sync_parent_directory(profile.path);
    }
    return false;
}

Publication publish_profile(Profile &profile, Intent &intent, bool &race) {
    intent.temp = profile.path + ".XXXXXX";
    if (!stage_file(profile, intent.temp, intent.data, intent.staged)) return Publication::Failed;
    auto pending = profile.journal + ".XXXXXX";
    file_version_t record{};
    if (!stage_file(profile, pending, intent.encode(profile), record)) {
        profile.change(intent.temp, nullptr, intent.staged);
        return Publication::Failed;
    }
    // No replace: an older writer must be resolved before taking its slot.
    auto base = profile.kind == ProfileKind::History ? &intent.base : nullptr;
    if (!profile.change(pending, profile.journal.c_str(), record, nullptr, nullptr, base)) {
        bool contention = errno == EAGAIN || errno == EEXIST;
        // Only removing our still-unpublished record proves we can discard its data.
        if (profile.change(pending, nullptr, record)) {
            profile.change(intent.temp, nullptr, intent.staged);
            race = contention;
            return Publication::Failed;
        }
    }
    return Publication::Unknown;
}

bool read_history(Profile &profile, ClosedTabHistory &history, file_version_t &version) {
    std::string data;
    return recover_profile(profile) && read_private(profile.path, version, data, profile.limit()) &&
           profile.pin() && (!version.filesystem || history.decode(data));
}

} // namespace

using Journal = SessionRestoreJournal;
using PaneState = Journal::State;
using WindowState = Journal::WindowState;

// SZT1–3 had no IDs. Their coordinates are stable within the exact source
// revision. Newer profiles already guarantee global uniqueness.
static void identify_layout(Layouts &layouts) {
    uint64_t next = 1;
    for (auto &w : layouts) {
        if (!w.id) w.id = next++;
        for (auto &d : w.dirs) if (!d.id) d.id = next++;
    }
}

struct JournalFile {
    Profile file;
    file_version_t revision{};
    int guard{-1};
    bool dirty{}, corrupt{};

    explicit JournalFile(ProfileKind kind) : file(kind) {}
    ~JournalFile() { if (guard >= 0) close(guard); }

    // Keep a separate inode locked through atomic replacements. The kernel
    // releases this lease on exit/crash; neither a recycled PID nor a past
    // confirmation can prove that a PTY is still alive.
    bool load(std::string &bytes, size_t limit) {
        if (!file.pin()) return false;
        guard = open((file.path + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        struct stat st{};
        if (guard < 0 || fstat(guard, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
            (st.st_mode & 077) || flock(guard, LOCK_EX | LOCK_NB)) return false;
        if (!read_private(file.path, revision, bytes, limit + 8) || !file.pin()) return false;
        if (!revision.filesystem) return true;
        corrupt = true;
        if (bytes.size() < 8) return false;
        uint64_t sum = 0;
        for (unsigned i = 0; i < 8; ++i) sum |= uint64_t(uint8_t(bytes[bytes.size()-8+i])) << (8*i);
        bytes.resize(bytes.size() - 8);
        corrupt = checksum(bytes) != sum;
        return !corrupt;
    }

    bool store(std::string bytes) {
        dirty = true;
        auto sum = checksum(bytes);
        for (unsigned i = 0; i < 8; ++i) bytes.push_back(char(sum >> (8*i)));
        auto temp = file.path + ".XXXXXX";
        file_version_t staged{};
        if (!file.pin() || !stage_file(file, temp, bytes, staged)) return false;
        if (!file.change(temp, file.path.c_str(), staged, revision.filesystem ? &revision : nullptr)) {
            file.change(temp, nullptr, staged);
            return false;
        }
        revision = staged;
        dirty = !sync_parent_directory(file.path);
        return !dirty;
    }

    bool erase() {
        if (revision.filesystem && !file.change(file.path, nullptr, revision)) return false;
        revision = {};
        return sync_parent_directory(file.path);
    }

};

struct RestoreOperation : JournalFile {
    Journal log;
    std::shared_ptr<SessionSet> group;
    bool bound{}, dispatching{};

    RestoreOperation() : JournalFile(ProfileKind::Restore) {}
    bool checkpoint() { return store(log.encode()); }
    bool acquire() {
        std::string bytes;
        if (!load(bytes, Journal::limit(max_profile))) return false;
        if (!revision.filesystem) return true;
        Layouts original;
        if (!log.decode(bytes, max_profile) || (!log.key.empty() && !valid_set(log.key)) ||
            !decode_layout(log.source, original) || original.size() != log.windows.size()) return false;
        identify_layout(original);
        for (size_t i = 0; i < original.size(); ++i) {
            auto &w = log.windows[i];
            auto &layout = original[i];
            if (w.id != layout.id || w.panes.size() != layout.dirs.size()) return false;
            uint64_t tab = 0;
            for (size_t j = 0; j < w.panes.size(); ++j) {
                if (layout.dirs[j].slot.first()) tab = layout.dirs[j].id;
                if (w.panes[j].id != layout.dirs[j].id || w.panes[j].tab != tab) return false;
            }
        }
        return true;
    }

    bool matches_disk() const {
        file_version_t version{};
        if (log.key.empty()) {
            std::string data;
            return read_private(session_path(ProfileKind::Automatic), version, data, max_profile) && data == log.source;
        }
        Catalog catalog;
        return catalog.read(version) && catalog.payload(log.key) == log.source;
    }

    Journal plan(const std::string &key, const std::string &source, const RestorePlan &restore) const {
        Journal next;
        next.key = key;
        next.source = source;
        for (auto &layout : restore.windows) {
            Journal::Window window;
            window.id = layout.id;
            uint64_t tab = 0;
            for (auto &dir : layout.dirs) {
                if (dir.slot.first()) tab = dir.id;
                Journal::Pane pane;
                pane.id = dir.id;
                pane.tab = tab;
                if (dir.identity.filesystem && dir.identity.generation) {
                    pane.folder = dir.path;
                    pane.identity = dir.identity;
                }
                if (dir.failed) {
                    pane.state = PaneState::Skipped;
                    for (auto &row : restore.repairs) {
                        if (restore.windows[row.window].dirs[row.tab].id != dir.id) continue;
                        pane.detail = row.error.empty() ? row.reason : row.error;
                        if (!row.error.empty() || row.target.path.empty()) pane.state = PaneState::Rejected;
                        break;
                    }
                }
                window.panes.push_back(std::move(pane));
            }
            next.windows.push_back(std::move(window));
        }
        return next;
    }
};

enum class HistoryEdit { Capture, Inspect, PlanRepair, Repair, Reopen, Check, Add, Claim, Failed, Remove, Clear, Disable, Enable };

PromptText ClosedProblem::description() const {
    return (pane ? msg("Pane ") + std::to_string(pane) + ": " : "") + diagnostic(reason);
}

static ClosedProblem closed_problem(const ClosedTab &entry, size_t *selected = nullptr) {
    if (entry.owner) return {"Unconfirmed restore"};
    for (size_t i = 0; i < entry.panes.size(); ++i) {
        const auto &pane = entry.panes[i];
        SessionDirectory dir{pane.path, pane.identity};
        auto problem = prepare_directory(dir);
        if (selected && (pane.slot.focused || !problem.empty())) *selected = i;
        if (!problem.empty()) return {problem, i + 1};
    }
    return {};
}

struct HistoryOperation {
    HistoryEdit edit;
    uint64_t generation;
    ClosedTab entry;
    ClosedTabHistory snapshot;
    RestorePlan plan;
    SessionDirectory root;
    bool skipped{};
    std::map<uint64_t, ClosedTab> choices;
    std::map<uint64_t, ClosedProblem> availability;
    file_version_t version{}, directory{}, base{}, staged{};
    uint64_t published_id{};
    std::function<void(HistoryOperation &)> complete;
    std::function<void(bool)> settled;
    bool claimed{};
    size_t remaining{};
    bool ready{true}, success{};
    std::atomic<bool> done{false};

    explicit HistoryOperation(HistoryEdit type, uint64_t epoch = 0) : edit(type), generation(epoch) {}
    bool execute();

    void inspect_repairs() {
        Layouts layouts(snapshot.entries.size());
        for (size_t i = 0; i < snapshot.entries.size(); ++i) {
            const auto &tab = snapshot.entries[i];
            if (tab.owner) continue; // An unconfirmed launch requires individual review.
            for (const auto &pane : tab.panes) {
                SessionDirectory dir{pane.path, pane.identity};
                dir.name = pane.name;
                dir.slot = pane.slot;
                layouts[i].dirs.push_back(std::move(dir));
            }
        }
        plan.inspect(layouts);
    }

    bool apply_repairs(ClosedTabHistory &history) {
        choices.clear();
        skipped = false;
        if (history.generation != generation || check_directory(root) != Location::Ready) return false;
        std::map<size_t, std::vector<const DirectoryRepair *>> accepted;
        for (auto &row : plan.repairs) {
            if (!row.selected) continue;
            auto &original = plan.windows[row.window].dirs[row.tab];
            auto &target = row.target;
            char resolved[PATH_MAX];
            if (check_directory(original) == Location::Ready || !under_prefix(target.path, root.path) ||
                !realpath(target.path.c_str(), resolved) || target.path != resolved ||
                check_directory(target) != Location::Ready) {
                skipped = true;
                continue;
            }
            accepted[row.window].push_back(&row);
        }
        for (const auto &[index, rows] : accepted) {
            auto updated = snapshot.entries[index];
            std::vector<size_t> panes;
            for (auto *row : rows) {
                panes.push_back(row->tab);
                updated.panes[row->tab].path = row->target.path;
                updated.panes[row->tab].identity = row->target.identity;
            }
            if (auto *saved = history.repair(updated, panes)) choices[saved->id] = *saved;
            else skipped = true;
        }
        return !choices.empty();
    }
};

struct ClosedTabQueue {
    std::deque<std::shared_ptr<HistoryOperation>> pending;
    std::shared_ptr<HistoryOperation> active;
    pthread_t worker{};
    TimerId timer{};
    std::weak_ptr<DialogPanel> prompt;
    bool failed{}, notified{};
    void fail(std::shared_ptr<HistoryOperation> item) {
        // A retry only persists data. Never defer a launch across a disk error.
        pending.erase(std::remove_if(pending.begin(), pending.end(), [](const auto &job) {
            return job->edit == HistoryEdit::Reopen;
        }), pending.end());
        if (item->edit == HistoryEdit::Add && std::any_of(pending.begin(), pending.end(), [](const auto &job) {
            return job->edit == HistoryEdit::Disable || job->edit == HistoryEdit::Clear;
        })) return;
        pending.push_front(std::move(item));
        failed = true;
        notified = false;
    }
    ~ClosedTabQueue() { if (active) pthread_join(worker, nullptr); }
};

// Retry only a proven lost journal race. Once installed, another reader may
// finish the operation and even remove the new entry before we return.
bool HistoryOperation::execute() {
    Profile profile(ProfileKind::History);
    if (edit == HistoryEdit::Check) return !profile.path.empty() && version_at(profile.path, version);
    if (complete && edit != HistoryEdit::Claim && edit != HistoryEdit::Repair) {
        if (!read_history(profile, snapshot, version)) return false;
        if (edit == HistoryEdit::PlanRepair) inspect_repairs();
        if (edit == HistoryEdit::Inspect) {
            for (const auto &item : snapshot.entries) {
                auto choice = choices.find(item.id);
                availability[item.id] = closed_problem(choice != choices.end() && item.matches(choice->second)
                                                        ? choice->second : item);
            }
        }
        return true;
    }
    profile.directory = directory;
    for (int attempt = 0; attempt < 8; ++attempt) {
        ClosedTabHistory history;
        Intent intent;
        if (!read_history(profile, history, intent.base)) return false;
        directory = profile.directory;
        // Recovery may have finished our installed journal after a failed
        // fsync. A later writer can already have consumed or evicted the ID.
        if (staged.filesystem && !same_version(intent.base, base)) {
            if (!intent.base.filesystem) return false;
            if (same_version(intent.base, staged) || history.generation != generation ||
                (edit == HistoryEdit::Add && history.last_id >= published_id))
                return sync_parent_directory(profile.path);
        }
        auto &entries = history.entries;
        if (edit == HistoryEdit::Repair) {
            if (!apply_repairs(history)) return false;
        } else if (edit == HistoryEdit::Add) {
            if (!history.enabled || history.generation != generation) return true;
            if (history.last_id == UINT64_MAX) return false;
            if (entries.size() == ClosedTabHistory::capacity) {
                auto oldest = std::find_if(entries.begin(), entries.end(), [](const auto &e) { return !e.owner; });
                if (oldest == entries.end()) return false;
                entries.erase(oldest);
            }
            entries.push_back(entry);
            entries.back().id = ++history.last_id;
        } else if (edit == HistoryEdit::Remove || edit == HistoryEdit::Failed || edit == HistoryEdit::Claim) {
            if (history.generation != generation) return true;
            auto it = std::find_if(entries.begin(), entries.end(), [&](const auto &e) { return e.matches(entry); });
            if (it == entries.end()) return !staged.filesystem || sync_parent_directory(profile.path);
            if (edit == HistoryEdit::Claim) {
                if (history.last_id == UINT64_MAX) return false;
                *it = entry; // includes only a picker-approved replacement, if any
                it->revision = ++history.last_id;
                it->owner = getpid();
                it->failure.clear();
            } else if (edit == HistoryEdit::Failed) {
                it->owner = 0;
                it->failure = entry.failure;
            } else entries.erase(it);
        } else {
            if (edit == HistoryEdit::Enable) {
                if (history.enabled) return true;
                if (generation != history.generation) return false;
                history.enabled = true;
            } else if (edit == HistoryEdit::Disable) history.enabled = false;
            if (history.generation == UINT64_MAX) return false;
            ++history.generation;
            entries.clear();
        }
        intent.data = history.encode();
        bool race = false;
        auto result = publish_profile(profile, intent, race);
        if (race) continue;
        if (result != Publication::Unknown) return false;
        base = intent.base;
        staged = intent.staged;
        published_id = history.last_id;
        ClosedTabHistory latest;
        file_version_t version{};
        if (!read_history(profile, latest, version) || !version.filesystem ||
            same_version(version, intent.base) || !sync_parent_directory(profile.path)) return false;
        if (same_version(version, intent.staged) && latest.encode() != intent.data) return false;
        // A later publication must descend from our guarded journal.
        if (latest.generation < history.generation || latest.last_id < history.last_id) return false;
        if (edit == HistoryEdit::Repair) {
            for (auto it = choices.begin(); it != choices.end();) {
                auto current = std::find_if(latest.entries.begin(), latest.entries.end(), [&](const auto &e) {
                    return e.matches(it->second);
                });
                if (current == latest.entries.end() || !closed_problem(*current).empty()) {
                    skipped = true;
                    it = choices.erase(it);
                } else ++it;
            }
        }
        if (edit == HistoryEdit::Claim) {
            for (const auto &current : latest.entries) {
                if (current.id != entry.id || current.revision != published_id ||
                    current.generation != generation || current.owner != uint64_t(getpid())) continue;
                entry = current;
                claimed = true;
                break;
            }
        }
        if (edit == HistoryEdit::Remove)
            return std::none_of(latest.entries.begin(), latest.entries.end(), [&](const auto &e) { return e.id == entry.id; });
        return true;
    }
    return false;
}

uint64_t LayoutIds::allocate_id(uint64_t requested) {
    if (requested && used_ids.insert(requested).second) return requested;
    if (!next_id && getentropy(&next_id, sizeof(next_id))) next_id = uint64_t(getpid()) << 32;
    while (!next_id || used_ids.count(next_id)) ++next_id;
    used_ids.insert(next_id);
    return next_id++;
}

// The worker owns only a snapshot, never a widget or a live PTY.
struct TerminalTabs::SessionWrite {
    enum class Task { Restore, InspectClear, Publish, Verify, Sync } task{Task::Publish};
    enum class Edit { Automatic, List, Save, Rename, Delete, Startup, Export, Preview, Import, Recover } edit{Edit::Automatic};
    std::string transfer_path;
    Catalog catalog;
    bool browsing_versions{};
    size_t revision{};

    int menu_rows() const {
        if (browsing_versions) return int(catalog.history.size()) + 1;
        return key.empty() ? int(catalog.sets.size()) + 4 : 5;
    }
    std::string key, destination, encoded;
    bool startup{}, named_restore{};
    file_version_t version{}, observed{}, directory{};
    Intent intent;
    Layouts baseline, layouts, candidate;
    RestorePlan restore;
    std::shared_ptr<RestoreOperation> operation;
    bool reviewing_restore{}, restart{}, resume{}, interrupted{}, recovery_only{};
    std::shared_ptr<HistoryOperation> closed_repair;
    Review approved;
    uint64_t close_generation{};
    std::string title;
    pthread_t thread{};
    Publication result{Publication::Failed};
    bool replace{}, needs_merge{}, unreadable{}, merged{}, recovery_failed{}, disk_only{};
    SessionConflict conflict;
    std::vector<bool> choices;
    std::atomic<bool> done{false};

    bool recover(Profile &profile) {
        profile.directory = directory;
        recovery_failed = !recover_profile(profile);
        if (!recovery_failed) directory = profile.directory;
        return !recovery_failed;
    }

    void verify_publication(Profile &profile) {
        profile.directory = directory;
        bool resolved = recover_profile(profile);
        file_version_t current{};
        if (!profile.pin() || !version_at(profile.path, current)) return;
        if (same_version(current, intent.staged)) {
            if (!matches_file(profile, profile.path, intent)) return;
            task = Task::Sync;
            result = resolved && sync_parent_directory(profile.path) ? Publication::Saved : Publication::Unsynced;
            return;
        }
        if (!resolved) return;
        if (task != Task::Sync && same_version(current, observed)) {
            task = Task::Publish;
            result = Publication::Failed;
            return;
        }
        // An intervening writer may already have merged our staged file.
        // Do not replay this snapshot over that writer's later edits.
        choices.clear();
        observed = current;
        task = Task::Sync;
        conflict = {"Another layout superseded this save."};
        result = Publication::Conflict;
    }

    bool prepare_catalog(std::string &data) {
        Catalog disk;
        if (!disk.read(observed)) return false;
        result = Publication::Conflict;
        conflict = {"Session set changed. Reopen the list to review."};
        if (disk.payload(key) != catalog.payload(key)) return false;
        // The history position and startup choice belong to the reviewed file.
        if (edit == Edit::Recover && (!same_version(version, observed) || disk.sets.count(key) ||
            !valid_set(key) || revision >= disk.history.size() ||
            disk.history[revision].payload != catalog.history[revision].payload)) return false;
        if (edit == Edit::Startup) {
            if (disk.startup != catalog.startup) return false;
            disk.startup = key;
        } else if (edit == Edit::Delete || edit == Edit::Rename) {
            if (!disk.sets.count(key) || (disk.startup == key) != (catalog.startup == key)) return false;
            if (edit == Edit::Rename) {
                if (disk.sets.count(destination)) return false;
                disk.sets.emplace(destination, disk.sets.at(key));
            } else disk.archive(key, 'D');
            disk.sets.erase(key);
            if (disk.startup == key) disk.startup = destination;
        } else {
            if (!disk.sets.count(key) && disk.sets.size() >= max_sets) {
                conflict = {"32 sets already saved. Delete a set first."};
                return false;
            }
            // A cached identity may have disappeared since the last cwd
            // sample. Never replace a good snapshot with a stale local path.
            if (edit == Edit::Import || edit == Edit::Recover) {
                bool changed = false;
                for (auto &row : restore.repairs) {
                    if (!row.selected) {
                        if (edit == Edit::Recover) changed = true;
                        continue;
                    }
                    row.error = prepare_directory(row.target);
                    if (!row.error.empty()) {
                        row.selected = false;
                        changed = true;
                    }
                }
                if (changed) {
                    result = Publication::Failed;
                    return false;
                }
                if (edit == Edit::Recover) {
                    // Only change directories; preserve all pane trees and IDs.
                    restore.approve();
                    layouts = restore.windows;
                    if (startup) disk.startup = key;
                } else layouts = selected_layouts(restore);
                if (layouts.empty()) return false;
            } else for (auto &window : layouts) for (auto dir : window.dirs) {
                if (check_directory(dir) == Location::Ready) continue;
                result = Publication::Failed;
                return false;
            }
            if (needs_merge) {
                Layouts remote;
                if (!decode_layout(disk.payload(key), remote)) return false;
                LayoutMerge merge(baseline, layouts, remote, choices);
                if (!merge.merge(candidate)) {
                    conflict = merge.conflict;
                    return false;
                }
                merged = true;
            } else candidate = layouts;
            result = Publication::Failed;
            if (!encode_layout(candidate, encoded)) return false;
            if (disk.sets.count(key) && disk.sets.at(key) != encoded)
                disk.archive(key, edit == Edit::Import ? 'I' : 'S');
            disk.sets[key] = encoded;
        }
        data = disk.encode();
        return true;
    }

    void publish() {
        Profile profile(edit == Edit::Automatic ? ProfileKind::Automatic : ProfileKind::Sets);
        // Rebuild from the immutable local snapshot on each CAS race. Never
        // treat a previous merge candidate as a fresh set of local edits.
        for (int attempt = 0; attempt < 3; ++attempt) {
            result = Publication::Failed;
            if (!recover(profile)) return;
            file_version_t current{};
            candidate.clear();
            conflict = {};
            merged = false;
            std::string data;
            if (edit != Edit::Automatic) {
                if (!prepare_catalog(data)) return;
            } else if (!version_at(profile.path, current)) return;
            else if (replace || layouts.empty()) {
                if (!same_version(current, version)) {
                    observed = current;
                    conflict = {"Layout changed since review."};
                    result = Publication::Conflict;
                    return;
                }
                observed = version;
                candidate = layouts;
            } else if (!unreadable && !needs_merge && same_version(current, version)) {
                observed = version;
                candidate = layouts;
            } else {
                Layouts disk;
                file_version_t inspected{};
                if (!read_session(inspected, disk)) return;
                // Choices are ordered by ID and field for this exact pair of snapshots.
                if (!same_version(inspected, observed)) choices.clear();
                observed = inspected;
                result = Publication::Conflict;
                if (unreadable || disk.empty()) {
                    conflict = {disk.empty() ? "Saved session was cleared." : "No shared session baseline."};
                    return;
                }
                LayoutMerge merge(baseline, layouts, disk, choices);
                if (!merge.merge(candidate)) {
                    conflict = merge.conflict;
                    return;
                }
                merged = true;
            }
            if (edit == Edit::Automatic && !encode_layout(candidate, data)) {
                result = Publication::Failed;
                return;
            }
            intent = {{}, std::move(data), observed, {}};
            bool race = false;
            result = publish_profile(profile, intent, race);
            if (race) continue;
            if (result == Publication::Unknown) {
                task = Task::Verify;
                verify_publication(profile);
            }
            return;
        }
        conflict = {"Session keeps changing. Retry the merge."};
        result = Publication::Conflict;
    }

    void execute() {
        recovery_failed = false;
        if (edit == Edit::Export) {
            result = export_set(transfer_path, key, layouts);
            return;
        }
        if (edit == Edit::Preview) {
            if (browsing_versions) {
                if (!decode_layout(catalog.history[revision].payload, layouts)) return;
                restore.inspect(layouts, true);
                result = Publication::Saved;
            } else if (preview_set(transfer_path, key, restore)) result = Publication::Saved;
            return;
        }
        if (task == Task::Sync || task == Task::Verify) {
            Profile profile(edit == Edit::Automatic ? ProfileKind::Automatic : ProfileKind::Sets);
            return verify_publication(profile);
        }
        if (edit != Edit::List && task == Task::Publish) return publish();
        if (!disk_only) {
            if (edit == Edit::List || startup || !key.empty()) {
                Profile sets(ProfileKind::Sets);
                if (!recover(sets)) return;
            }
            if (edit != Edit::List && (startup || key.empty())) {
                Profile automatic(ProfileKind::Automatic);
                if (!recover(automatic)) return;
            }
        }
        if (edit == Edit::List) {
            if (catalog.read(version)) result = Publication::Saved;
            return;
        }
        if (task == Task::Restore && restore.approved) {
            // The review may have stayed open while another process saved.
            file_version_t current{};
            if (named_restore) {
                Catalog latest;
                if (!latest.read(current)) return;
                result = latest.payload(key) == encoded ? Publication::Saved : Publication::Conflict;
            } else {
                if (!version_at(session_path(ProfileKind::Automatic), current)) return;
                result = same_version(current, version) ? Publication::Saved : Publication::Conflict;
            }
            return;
        }
        if (task == Task::Restore && (startup || !key.empty())) {
            file_version_t catalog_version{};
            Catalog latest;
            if (!latest.read(catalog_version)) {
                // A broken set index must not prevent a normal terminal
                // launch or turn an empty fallback into a saved session.
                named_restore = true;
                return;
            }
            if (key.empty() && !interrupted) key = latest.startup;
            if (!key.empty()) {
                named_restore = true;
                if (!encoded.empty() && encoded != latest.payload(key)) {
                    result = Publication::Conflict;
                    return;
                }
                encoded = latest.payload(key);
                if (decode_layout(encoded, layouts)) result = Publication::Saved;
                return;
            }
        }
        if (task == Task::Restore) {
            if (read_private(session_path(ProfileKind::Automatic), version, encoded, max_profile) &&
                (!version.filesystem || decode_layout(encoded, layouts))) result = Publication::Saved;
            return;
        }
        if (task == Task::InspectClear) {
            if (read_session(version, layouts) || (task == Task::InspectClear && version.filesystem))
                result = Publication::Saved;
            return;
        }
    }

    static void *run(void *arg) {
        auto &job = *static_cast<SessionWrite *>(arg);
        job.execute();
        if (job.task == Task::Restore && job.result == Publication::Saved && !job.restore.approved) {
            if (!job.restore.joining) identify_layout(job.layouts);
            job.restore.inspect(job.layouts);
        }
        job.done = true;
        return nullptr;
    }
};

void TerminalTabs::run_session_job(Job job) {
    job->done = false;
    job->result = job->task == SessionWrite::Task::Sync ? Publication::Unsynced :
        job->task == SessionWrite::Task::Verify ? Publication::Unknown : Publication::Failed;
    stay_open_ = false;
    write_ = job;
    bool saving = job->edit != SessionWrite::Edit::List && job->edit != SessionWrite::Edit::Preview &&
                  job->task != SessionWrite::Task::Restore &&
                  job->task != SessionWrite::Task::InspectClear;
    if (pthread_create(&job->thread, nullptr, SessionWrite::run, job.get())) {
        write_.reset();
        return session_result(job);
    }
    if (!tabs_.empty()) {
        if (auto *focus = window_.focused_widget()) previous_focus_ = focus->weak_from_this();
        if (saving)
            dialog_->present(msg("Saving terminal session…"), msg("The write will finish in the background.\nCancel keeps this window open."), msg("Stay Open"), {});
        else dialog_->present(msg("Reading terminal session…"), msg("Cancel returns to your tabs."), msg("Back"), {});
    }
    write_timer_ = Application::instance()->set_interval(25, [weak = weak_from_this()] {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self || !self->write_ || !self->write_->done) return;
        auto job = self->write_;
        self->finish_session_write();
        if (!self->stay_open_) self->dialog_->dismiss();
        self->session_result(job);
    });
}

void TerminalTabs::finish_session_write() {
    if (!write_) return;
    if (write_timer_ && Application::instance()) Application::instance()->cancel_timer(write_timer_);
    write_timer_ = 0;
    pthread_join(write_->thread, nullptr);
    write_.reset();
}

void TerminalTabs::session_result(Job job) {
    using Task = SessionWrite::Task;
    if (job->recovery_failed) {
        if (stay_open_) return;
        if (tabs_.empty()) {
            add_child(dialog_);
            dialog_->arrange({0, 0, width(), height()});
        }
        bool reading = job->task == Task::Restore || job->edit == SessionWrite::Edit::List;
        dialog_->present(msg("Session recovery pending"), msg("Check disk space and permissions.\nRetry verifies the interrupted save."),
            msg("Retry"), [this, job] { run_session_job(job); }, reading ? msg("Open Disk") : msg("Keep Disk"), [this, job, reading] {
                if (!reading) return;
                job->disk_only = true;
                run_session_job(job);
            });
        return;
    }
    if (job->edit != SessionWrite::Edit::Automatic) return set_result(job);
    if (job->task == Task::Restore) {
        if (!stay_open_) apply_restore(job);
        return;
    }
    if (job->task == Task::InspectClear) {
        if (stay_open_) return;
        if (job->result != Publication::Saved) return session_notice(msg("Cannot access the saved session."));
        dialog_->present(msg("Clear saved session?"), msg("Tabs stay open. No windows will save on exit."),
            msg("Clear"), [this, job] {
                // Publish a tombstone even when the file was absent at startup.
                job->layouts.clear();
                job->task = Task::Publish;
                run_session_job(job);
            });
        return;
    }

    bool clearing = job->layouts.empty();
    if (job->result == Publication::Saved || job->result == Publication::Unsynced) {
        workspace_.version = job->intent.staged;
        workspace_.directory = job->directory;
        workspace_.baseline = job->layouts;
        workspace_.needs_merge = job->merged;
        workspace_.unreadable = false;
        for (const auto &window : job->candidate) {
            workspace_.ids.used_ids.insert(window.id);
            for (const auto &tab : window.dirs) workspace_.ids.used_ids.insert(tab.id);
        }
        workspace_.partial_restore = false;
        if (clearing) {
            workspace_.save_on_close = false;
            workspace_.closed.clear();
        }
    }
    if (stay_open_) return;
    auto proceed = [this, job] {
        if (!job->layouts.empty()) request_close(nullptr, job->approved, true, job->close_generation);
    };
    auto retry = [this, job] { run_session_job(job); };
    switch (job->result) {
    case Publication::Saved:
        return proceed();
    case Publication::Conflict:
        if (job->conflict.decision) {
            dialog_->present(job->conflict.title(), job->conflict.detail(),
                msg("Use Local"), [job, retry] { job->choices.push_back(false); retry(); },
                msg("Use Disk"), [job, retry] { job->choices.push_back(true); retry(); });
            break;
        }
        if (job->task == Task::Sync) {
            dialog_->present(msg("Saved session changed"), job->conflict.title() + msg("\nCancel returns to your tabs."),
                             msg("Keep Disk"), proceed);
            break;
        }
        dialog_->present(msg("Session conflict"), job->conflict.title() + msg("\nKeep Disk discards local changes."),
            msg("Keep Disk"), proceed, msg("Review"), [this, job, retry, clearing] {
                dialog_->present(msg("Replace saved session?"), msg("Retry checks the latest layout.\nReplacement discards all disk-only edits."),
                    msg("Retry"), retry, clearing ? msg("Clear") : msg("Replace"), [this, job] {
                        job->version = job->observed;
                        job->replace = true;
                        job->task = Task::Publish;
                        run_session_job(job);
                    });
            });
        break;
    case Publication::Unknown:
        dialog_->present(msg("Save outcome unknown"), msg("Check the published version before retrying.\nCancel returns to your tabs."),
                         msg("Check"), retry);
        break;
    case Publication::Unsynced:
        job->task = Task::Sync;
        dialog_->present(msg("Directory sync failed"), msg("Layout published, but may not survive a crash.\nRetry sync or accept the risk."),
                         msg("Retry"), retry, clearing ? msg("Accept") : msg("Close"), proceed);
        break;
    case Publication::Failed:
        dialog_->present(clearing ? msg("Cannot clear session") : msg("Cannot save session"),
            msg("Check free space and permissions.\nCancel returns to your tabs."), msg("Retry"), retry,
            clearing ? msg("Keep Disk") : msg("Skip Save"), proceed);
        break;
    }
}

PromptText TerminalTabs::tab_caption(const TerminalWidget &tab) const {
    auto it = names_.find(&tab);
    const auto &title = it == names_.end() ? tab.title() : it->second;
    if (tab.closing()) return msg("[Closing] ") + title;
    auto shell = shell_dirs_.find(&tab);
    if (shell != shell_dirs_.end() && shell->second.failed)
        return msg("[Retry] ") + (title.empty() ? shell->second.path : title);
    if (tab.finished()) {
        const auto status = tab.exit_label();
        auto split = status.find(' ');
        auto prefix = split == status.npos ? status : status.substr(0, split + 1);
        return "[" + msg(prefix.c_str()) + status.substr(prefix.size()) + "] " + title;
    }
    return title;
}

class SessionMenu final : public ListBox {
public:
    explicit SessionMenu(std::function<void()> dismissed) : dismissed_(std::move(dismissed)) {
        set_visible(false);
        set_wants_tab(true);
        on_activated.connect([this](int) { ++activations_; });
    }

private:
    void on_mouse_down(MouseEvent &event) override {
        // Activation can replace this menu with a submenu in the same click.
        auto serial = activations_;
        int before = selected();
        ListBox::on_mouse_down(event);
        if (serial == activations_ && is_visible() && selected() != before) activate_selection();
    }
    void on_mouse_wheel(MouseEvent &event) override {
        // Even a one-row menu must not skip every other session.
        restore_view(first_visible() + (event.wheel() < 0 ? -1 : 1));
        event.accept();
    }
    void on_focus_out(Event &) override {
        set_visible(false);
        dismissed_();
    }
    std::function<void()> dismissed_;
    uint64_t activations_{};
};

PromptText TerminalTabs::FolderSource::label() const {
    return msg("Tab ") + std::to_string(tab) + msg(" / Pane ") + std::to_string(pane) + title;
}

void TerminalTabs::browse_folders(FolderScope scope, Tab origin) {
    if (tabs_.empty() || closing_window_ || dialog_->is_visible()) return;
    if (scope == FolderScope::Project && failed_project_) return recover_project();
    cancel_drag();
    hide_sessions();
    exporting_folders_ = scope == FolderScope::Project;
    const bool choosing = scope == FolderScope::Selection || exporting_folders_;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (!choosing && int(i) != active_tab_) continue;
        const auto &panes = tabs_[i].panes;
        for (size_t j = 0; j < panes.size(); ++j) {
            const auto &view = panes[j].view;
            if (scope == FolderScope::Pane && view != origin) continue;
            if (choosing && (view->closing() || view->finished())) continue;
            auto leader = view->activity().leader;
            if (choosing && leader <= 1) continue;
            SessionDirectory dir{view->working_directory()};
            // A saved path is never a source. Only reuse its identity when
            // procfs independently reports the same name for this pane.
            auto saved = shell_dirs_.find(view.get());
            if (saved != shell_dirs_.end() && saved->second.path == dir.path)
                dir.identity = saved->second.identity;
            PromptText label;
            std::string problem;
            if (exporting_folders_) {
                auto title = tab_caption(*tabs_[i].selected);
                if (!title.en.empty() && valid_name(title.en) && valid_name(title.pl)) label = " · " + title;
                if (saved != shell_dirs_.end()) dir.id = saved->second.id;
                if (!clean_path(dir.path, true)) problem = "Folder unavailable";
                else if (check_directory(dir) != Location::Ready || access(dir.path.c_str(), R_OK | X_OK))
                    problem = "Unavailable or replaced";
            } else if (clean_path(dir.path) && !dir.identity.filesystem) check_directory(dir);
            bool selected = !choosing || (exporting_folders_ && problem.empty());
            folder_sources_.push_back({view, leader, i + 1, j + 1, std::move(label), std::move(dir), selected, std::move(problem)});
        }
    }
    if (folder_sources_.empty()) return session_notice(msg("No running panes available."));
    if (choosing) return show_folders(1);
    open_folders(std::move(folder_sources_));
}

void TerminalTabs::show_folders(int index) {
    std::vector<ListEntry> rows(1);
    ProjectFolders project;
    size_t count = 0;
    for (const auto &source : folder_sources_) {
        count += source.selected;
        const auto &path = source.directory.path;
        if (exporting_folders_) {
            std::string status = reason_text(source.problem);
            if (status.empty()) status = !source.selected ? tr("Available") :
                project.add(source.directory) ? tr("Ready") : tr("Duplicate · saved once");
            rows.push_back({(source.selected ? "[x] " : "[ ] ") + source.label().text() +
                            (clean_path(path, true) ? " — " + folder_label(path) : ""), status, {}});
            continue;
        }
        rows.push_back({(source.selected ? "[x] " : "[ ] ") + source.label().text() + " — " +
                        (clean_path(path) ? path : tr("Folder unavailable")), {}, {}});
    }
    if (exporting_folders_)
        rows.front() = {tr("Save project folders (.files0)…"), std::to_string(count) + tr(" selected · ") +
                        std::to_string(project.identities.size()) + tr(" unique"), {}};
    else rows.front() = {tr("Open selected folders in Szponter"), std::to_string(count) + tr(" selected"), {}};
    layout_tabs(false);
    sessions_->set_entries(std::move(rows), sessions_->is_visible());
    sessions_->set_selected(index);
    sessions_->set_visible(true);
    sessions_->set_focus();
}

void TerminalTabs::select_folder(int index) {
    if (size_t(index) > folder_sources_.size()) return;
    if (index) {
        auto &source = folder_sources_[index - 1];
        if (source.problem.empty()) source.selected = !source.selected;
        return show_folders(index);
    }
    if (std::none_of(folder_sources_.begin(), folder_sources_.end(), [](const auto &s) { return s.selected; }))
        return show_folders(1);
    if (exporting_folders_) return export_folders(std::move(folder_sources_));
    open_folders(std::move(folder_sources_));
}

bool TerminalTabs::current_folder(const FolderSource &source) const {
    auto view = source.view.lock();
    if (!view || view->parent() != this || view->closing() || view->finished() ||
        source.leader <= 1 || view->activity().leader != source.leader) return false;
    auto saved = shell_dirs_.find(view.get());
    auto dir = source.directory;
    if (dir.id && (saved == shell_dirs_.end() || saved->second.id != dir.id)) return false;
    // working_directory also checks the live child, parent and session IDs.
    return dir.identity.filesystem && check_directory(dir) == Location::Ready &&
           !access(dir.path.c_str(), R_OK | X_OK) && view->working_directory() == dir.path;
}

struct TerminalTabs::ProjectExport {
    std::vector<FolderSource> sources;
    ProjectFolders project;
    FilePicker::SaveTarget target;
    int error{};
};

void TerminalTabs::export_folders(std::vector<FolderSource> sources) {
    hide_sessions();
    auto job = std::make_shared<ProjectExport>();
    job->sources = std::move(sources);
    for (const auto &source : job->sources) if (source.selected) job->project.add(source.directory);
    pick_project_target(job);
}

void TerminalTabs::pick_project_target(std::shared_ptr<ProjectExport> job) {
    project_picker_ = terminal_picker("Save project folders", true, home_directory(), &window_,
        std::vector<FilePicker::Filter>{{"NUL paths", {"files0"}}});
    project_picker_->set_save_extension(".files0");
    project_picker_->set_save_requirements({job->project.files0.size()});
    project_picker_->on_save().connect([weak = weak_from_this(), job](const FilePicker::SaveTarget &target) {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self || self->closing_window_ || self->retired_) return;
        job->target = target;
        self->save_project(job);
    });
    project_picker_->on_close.connect([weak = weak_from_this()] {
        Application::instance()->set_timeout(0, [weak] {
            auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
            if (!self || !self->project_picker_ || self->project_picker_->is_visible()) return;
            self->project_picker_.reset();
            if (self->failed_project_ && !self->dialog_->is_visible()) self->recover_project();
        });
    });
    project_picker_->show();
}

void TerminalTabs::save_project(std::shared_ptr<ProjectExport> job) {
    bool stale = false;
    auto result = export_project(job->target, job->project, job->error, [&] {
        // Validate even duplicates: each represents a reviewed live pane.
        for (const auto &source : job->sources) if (source.selected && !current_folder(source)) {
            stale = true;
            return false;
        }
        return true;
    });
    failed_project_.reset();
    if (stale) return session_notice(msg("A session or folder changed. Review project folders again."));
    if (result == Publication::Unsynced) return session_notice(msg("Project saved, but directory sync failed."));
    if (result == Publication::Saved)
        return session_notice(msg("Saved ") + std::to_string(job->project.identities.size()) + msg(" unique folders to\n") + job->target.path);
    failed_project_ = job;
    recover_project();
}

void TerminalTabs::recover_project() {
    auto job = failed_project_;
    if (!job || closing_window_ || retired_ || (project_picker_ && project_picker_->is_visible())) return;
    auto detail = msg("files0 · ") + std::to_string(job->project.files0.size()) + msg(" bytes\n") + job->target.path;
    dialog_->present(project_error(job->error, ExportRecovery::reason(job->error)), detail,
        msg("Save elsewhere…"), [this, job] { pick_project_target(job); },
        msg("Retry / discard…"), [this, job, detail] {
            dialog_->present(msg("Unsaved project folders"), detail,
                msg("Retry"), [this, job] { save_project(job); },
                msg("Discard export"), [this] { failed_project_.reset(); });
        });
}

void TerminalTabs::open_folders(std::vector<FolderSource> sources) {
    hide_sessions();
    namespace Launch = SzpontDesktop::DocumentLaunch;
    struct Batch {
        std::map<pid_t, PromptText> children;
        std::deque<PromptText> errors;
        TimerId timer{};
    };
    auto batch = std::make_shared<Batch>();
    std::vector<file_version_t> opened;
    for (auto &source : sources) {
        if (!source.selected) continue;
        auto view = source.view.lock();
        auto &dir = source.directory;
        auto label = source.label();
        if (clean_path(dir.path)) label = label + "\n" + dir.path;
        auto fail = [&](const PromptText &reason) { batch->errors.push_back(reason + "\n" + label); };
        if (!view || view->parent() != this || view->closing() || view->finished() ||
            source.leader <= 1 || view->activity().leader != source.leader) {
            fail(msg("Session ended, moved or restarted"));
            continue;
        }
        if (!clean_path(dir.path)) {
            fail(msg("Cannot read the live session folder"));
            continue;
        }
        if (!dir.identity.filesystem) {
            fail(access(dir.path.c_str(), F_OK) && errno == ENOENT ? msg("Folder missing") : msg("Cannot verify folder access"));
            continue;
        }
        auto error = prepare_directory(dir);
        if (!error.empty() || access(dir.path.c_str(), R_OK | X_OK)) {
            fail(error.empty() ? msg("Folder inaccessible") : diagnostic(error));
            continue;
        }
        std::vector<std::string> args{Launch::file_manager};
        // DirectoryRequest excludes trailing slashes. The filesystem root
        // has no replaceable final component; use its absolute CLI operand.
        if (dir.path == "/") args.push_back(dir.path);
        else {
            auto slash = dir.path.rfind('/');
            auto parent = dir.path.substr(0, slash ? slash : 1);
            Launch::File file{dir.path, dir.identity, {}};
            args.insert(args.end(), {Launch::directory, dir.path});
            if (szpont_lversion(parent.c_str(), &file.parent) || !Launch::attach(args, {file})) {
                fail(msg("Cannot verify parent folder"));
                continue;
            }
        }
        if (view->working_directory() != dir.path) {
            fail(msg("Session ended or folder changed; select again"));
            continue;
        }
        if (std::any_of(opened.begin(), opened.end(), [&](const auto &id) {
                return Launch::same_object(id, dir.identity);
            })) continue;
        std::vector<char *> argv;
        for (auto &arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        pid_t pid = fork();
        if (!pid) {
            if (setsid() < 0) _exit(126);
            int null = open("/dev/null", O_RDWR);
            if (null < 0) _exit(126);
            for (int fd = 0; fd <= STDERR_FILENO; ++fd)
                if (fd != null && dup2(null, fd) < 0) _exit(126);
            if (null > STDERR_FILENO) close(null);
            execv(Launch::file_manager, argv.data());
            _exit(127);
        }
        if (pid < 0) {
            fail(msg("Cannot start Szponter"));
            continue;
        }
        opened.push_back(dir.identity);
        batch->children.emplace(pid, std::move(label));
    }
    // Reap only our file managers, even if their originating window closes.
    // Keep failures queued while another modal prompt owns the window.
    batch->timer = Application::instance()->set_interval(250, [weak = weak_from_this(), batch] {
        for (auto it = batch->children.begin(); it != batch->children.end();) {
            int status{};
            auto result = waitpid(it->first, &status, WNOHANG);
            if (!result || (result < 0 && errno == EINTR)) { ++it; continue; }
            int code = result > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            if (code) {
                auto reason = code == Launch::stale_result ? msg("Folder changed or inaccessible") :
                                     code == 126 || code == 127 ? msg("Cannot start Szponter") : msg("Szponter failed");
                batch->errors.push_back(reason + ("\n" + it->second));
            }
            it = batch->children.erase(it);
        }
        if (!batch->errors.empty()) {
            auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
            if (self && (self->dialog_->is_visible() || self->closing_window_)) return;
            if (self) self->session_notice(batch->errors.front());
            else std::fprintf(stderr, "szponterm: %s\n", batch->errors.front().text().c_str());
            batch->errors.pop_front();
        }
        if (batch->children.empty() && batch->errors.empty()) Application::instance()->cancel_timer(batch->timer);
    });
}

struct TerminalTabs::Transcript {
    struct Source {
        std::weak_ptr<TerminalWidget> view;
        size_t tab, pane;
        PromptText title;
        std::string header() const {
            return tr("=== Tab ") + std::to_string(tab) + tr(" / Pane ") + std::to_string(pane) + title.text() + " ===";
        }
    };
    std::vector<Source> sources;
    std::vector<size_t> order;
    bool history{}, preview{};
    int rows() const { return preview ? 2 + int(order.size()) : 3 + int(sources.size()); }
};

void TerminalTabs::choose_transcript() try {
    if (tabs_.empty() || closing_window_ || dialog_->is_visible()) return;
    cancel_drag();
    hide_sessions();
    auto draft = std::make_shared<Transcript>();
    for (size_t i = 0; i < tabs_.size(); ++i) {
        const auto &panes = tabs_[i].panes;
        for (size_t j = 0; j < panes.size(); ++j) {
            const auto &view = panes[j].view;
            if (!view->transcript_source()) continue;
            auto caption = tab_caption(*view);
            const auto &title = caption.en;
            bool safe = !title.empty() && valid_name(title) && valid_name(caption.pl);
            for (size_t pos = 0; safe && pos < title.size();) {
                auto cp = StringUtils::decode_utf8(title, pos);
                safe = !(cp >= 0x80 && cp <= 0x9f) && cp != 0x2028 && cp != 0x2029;
            }
            draft->sources.push_back({view, i + 1, j + 1, safe ? " — " + caption : PromptText{}});
        }
    }
    if (draft->sources.empty()) return session_notice(msg("No running terminals to export"));
    transcript_ = std::move(draft);
    show_transcript(3);
} catch (const std::bad_alloc &) {
    hide_sessions();
    session_notice(msg("Not enough memory for transcript"));
}

void TerminalTabs::show_transcript(int selected) {
    const auto &draft = *transcript_;
    std::vector<ListEntry> rows;
    std::string range = draft.history ? tr("Full history") : tr("Visible rows");
    if (draft.preview) {
        rows.push_back({tr("Save UTF-8 transcript…"), range, {}});
        rows.push_back({tr("Back to selection"), tr("Click header to move up"), {}});
        for (auto index : draft.order) rows.push_back({draft.sources[index].header(), {}, {}});
    } else {
        rows.push_back({draft.order.empty() ? tr("Choose panes below in export order") : tr("Preview headers and order…"),
                        std::to_string(draft.order.size()) + tr(" selected"), {}});
        rows.push_back({tr("Range: ") + range, tr("Click to switch"), {}});
        rows.push_back({draft.order.empty() ? tr("Select all panes") : tr("Clear selection"), tr("Select in export order"), {}});
        for (size_t i = 0; i < draft.sources.size(); ++i) {
            auto it = std::find(draft.order.begin(), draft.order.end(), i);
            auto mark = it == draft.order.end() ? "[ ] " : "[" + std::to_string(it - draft.order.begin() + 1) + "] ";
            rows.push_back({mark + draft.sources[i].header(), {}, {}});
        }
    }
    layout_tabs(false);
    sessions_->set_entries(std::move(rows), sessions_->is_visible());
    sessions_->set_selected(selected);
    sessions_->set_visible(true);
    sessions_->set_focus();
}

void TerminalTabs::select_transcript(int index) try {
    auto draft = transcript_;
    if (index >= draft->rows()) return;
    auto &order = draft->order;
    if (!draft->preview) {
        if (index == 0) {
            if (order.empty()) return show_transcript(3);
            draft->preview = true;
        } else if (index == 1) draft->history = !draft->history;
        else if (index == 2) {
            if (order.empty()) {
                for (size_t i = 0; i < draft->sources.size(); ++i) order.push_back(i);
            } else order.clear();
        } else {
            size_t source = index - 3;
            auto it = std::find(order.begin(), order.end(), source);
            if (it == order.end()) order.push_back(source);
            else order.erase(it);
        }
        return show_transcript(index);
    }
    if (index == 1) {
        draft->preview = false;
        return show_transcript(0);
    }
    if (index >= 2) {
        if (index > 2) std::swap(order[index - 2], order[index - 3]);
        return show_transcript(std::max(2, index - 1));
    }

    hide_sessions();
    // Capture every source in one UI dispatch, before opening the picker.
    std::string document;
    for (auto i : order) {
        const auto &source = draft->sources[i];
        auto view = source.view.lock();
        if (!view || view->parent() != this) return session_notice(msg("Pane closed or moved; select again"));
        const auto header = source.header();
        const auto extra = header.size() + (document.empty() ? 1 : 3);
        if (extra > max_text_bytes - document.size()) return session_notice(msg("Transcript exceeds 2 MiB"));
        if (!document.empty()) document += "\n\n";
        document += header;
        document += '\n';
        if (auto error = view->append_transcript(document, draft->history)) return session_notice(diagnostic(error));
    }
    current()->export_transcript(std::move(document));
} catch (const std::bad_alloc &) {
    hide_sessions();
    session_notice(msg("Not enough memory for transcript"));
}

TerminalTabs::TerminalTabs(Window &window, Workspace &workspace)
    : Widget("TerminalTabs"), workspace_(workspace), window_order_(workspace.next_order++), window_(window) {
    dialog_ = std::make_shared<TerminalDialog>();
    sessions_ = std::make_shared<SessionMenu>([this] {
        menu_job_.reset(); closed_tabs_.reset(); transcript_.reset(); pane_targets_.clear(); folder_sources_.clear(); actions_.clear();
    });
    sessions_->on_activated.connect([this](int index) {
        if (sessions_->is_visible() && menu_job_ && !dialog_->is_visible() && !closing_window_)
            return select_set(index);
        // Every mutation of tabs_ dismisses the menu via switch_tab.
        if (!sessions_->is_visible() || dialog_->is_visible() || closing_window_ || index < 0) return;
        if (!actions_.empty()) {
            if (size_t(index) >= actions_.size()) return;
            auto invoke = std::move(actions_[index].invoke);
            hide_sessions();
            return invoke(*this);
        }
        if (!pane_targets_.empty()) {
            if (size_t(index) < pane_targets_.size()) move_pane(pane_targets_[index]);
            return;
        }
        if (!folder_sources_.empty()) return select_folder(index);
        if (transcript_) return select_transcript(index);
        if (closed_tabs_) return select_history(index);
        if (index < static_cast<int>(tabs_.size())) switch_tab(index);
        else if (index == static_cast<int>(tabs_.size())) reopen_tab();
        else if (index == static_cast<int>(tabs_.size()) + 1) show_history();
        else if (index == static_cast<int>(tabs_.size()) + 2) choose_documents(false);
        else if (index == static_cast<int>(tabs_.size()) + 3) choose_documents(true);
        else if (index == static_cast<int>(tabs_.size()) + 4) choose_project(true);
        else if (index == static_cast<int>(tabs_.size()) + 5) choose_project(false);
        else if (index == static_cast<int>(tabs_.size()) + 6) show_actions(current());
    });
    name_input_->set_visible(false);
    repairs_ = std::make_shared<ListBox>();
    repairs_->set_visible(false);
    repairs_->set_wants_tab(true);
    repairs_->on_activated.connect([this](int index) {
        if (project_review_) select_project(index);
        else if (preview_) select_document(index);
        else select_repair(index);
    });
    dialog_->add_child(repairs_);
    set_input_hint(msg("Automatic title"));
    dialog_->add_child(name_input_);
    name_input_->on_return_pressed.connect([this](const std::string &name) {
        auto submit = submit_input_;
        auto tab = editing_.lock();
        dialog_->dismiss();
        if (submit) return submit(name);
        apply_name(tab, name);
    });
    dialog_->on_dismissed.connect([this] {
        if (repairs_) repairs_->set_visible(false);
        preview_.reset();
        if (scanning_) scanning_->cancelled = true;
        if (launching_) launching_->cancelled = true;
        project_review_.reset();
        repair_job_.reset();
        // Cancelling the prompt cannot strand a batch waiting for its write.
        if (auto queue = workspace_.history; queue && (waiting_history_ ||
            (queue->failed && std::any_of(queue->pending.begin(), queue->pending.end(),
                [](const auto &job) { return bool(job->settled); })))) queue->notified = false;
        if (write_) stay_open_ = true;
        name_input_->set_visible(false);
        submit_input_ = {};
        editing_.reset();
        if (tabs_.empty()) {
            // Confirmation callbacks run after dismissal. A recovery retry
            // reuses this empty window and must not start a fallback shell.
            Application::instance()->set_timeout(0, [weak = weak_from_this()] {
                auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
                if (self && self->tabs_.empty() && !self->write_ && !self->pending_ && !self->launching_ && !self->dialog_->is_visible())
                    self->retire(1);
            });
            return;
        }
        reviewed_tab_.reset();
        sync_attention();
        // DialogPanel dismisses before invoking its confirmation callback.
        // Let the close commit first so a dying PTY never gets a focus-in.
        Application::instance()->set_timeout(0, [weak = weak_from_this(), previous = previous_focus_] {
            auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
            if (self && !self->restore_dirs_.empty()) self->restore_next();
            if (self && self->close_after_spawn_ && !self->pending_ && self->restore_dirs_.empty() && self->reopening_.empty() &&
                !self->dialog_->is_visible()) {
                self->close_after_spawn_ = false;
                self->close_window();
            }
            if (!self || self->closing_window_ || self->tabs_.empty() || self->dialog_->is_visible() ||
                self->window_.focused_widget()) return;
            auto tab = self->current();
            if (tab->closing()) return;
            auto focus = std::dynamic_pointer_cast<Widget>(previous.lock());
            if (focus && (focus == tab || focus->parent() == tab.get())) focus->set_focus();
            else tab->restore_input_focus();
        });
    });
    profile_connection_ = TerminalProfiles::instance().changed.connect([this] {
        arrange(bounds());
        update();
    });
}

TerminalTabs::~TerminalTabs() {
    if (scan_timer_ && Application::instance()) Application::instance()->cancel_timer(scan_timer_);
    if (scanning_) {
        scanning_->cancelled = true;
        pthread_join(scanning_->worker, nullptr);
    }
    X11Backend::instance().cancel_pastes(this);
    finish_session_write();
    if (directory_timer_ && Application::instance()) Application::instance()->cancel_timer(directory_timer_);
    if (drag_timer_ && Application::instance()) Application::instance()->cancel_timer(drag_timer_);
    TerminalProfiles::instance().changed.disconnect(profile_connection_);
}

bool TerminalTabs::TerminalTab::contains(const TerminalWidget *view) const {
    return std::any_of(panes.begin(), panes.end(), [view](const Pane &p) { return p.view.get() == view; });
}

void TerminalTabs::TerminalTab::select(Tab view) {
    selected = view;
    for (auto &pane : panes) pane.slot.focused = pane.view == view;
}

void TerminalTabs::TerminalTab::collapse(size_t preferred) {
    std::vector<PaneSlot *> slots;
    for (auto &p : panes) slots.push_back(&p.slot);
    prune_slots(slots, preferred);
    for (auto &p : panes) if (p.slot.focused) selected = p.view;
}

std::vector<TerminalTabs::Tab> TerminalTabs::all_panes() const {
    std::vector<Tab> result;
    for (const auto &tab : tabs_) for (const auto &pane : tab.panes) result.push_back(pane.view);
    return result;
}

bool TerminalTabs::has_bell(const Tab &selected) const {
    for (const auto &tab : tabs_) if (tab.selected == selected)
        for (const auto &pane : tab.panes) if (unread_bells_.count(pane.view.get())) return true;
    return false;
}

// Mouse focus is dispatched directly to the widget (or its search controls).
void TerminalTabs::sync_pane_focus() {
    if (tabs_.empty() || closing_window_ || dialog_->is_visible()) return;
    auto &tab = tabs_[active_tab_];
    if (tab.panes.size() < 2) return;
    for (Object *p = window_.focused_widget(); p && p != this; p = p->parent()) {
        for (const auto &pane : tab.panes) if (pane.view.get() == p) {
            if (pane.view == tab.selected || pane.view->closing()) return;
            tab.select(pane.view);
            layout_tabs(true);
            update_hints();
            sync_attention();
            sync_window_title();
            update();
            return;
        }
    }
}

void TerminalTabs::cycle_pane(int step) {
    auto &tab = tabs_[active_tab_];
    int n = int(tab.panes.size());
    int index = 0;
    while (tab.panes[index].view != tab.selected) ++index;
    for (int i = 0; i < n; ++i) {
        index = (index + step + n) % n;
        if (tab.panes[index].view->closing()) continue;
        tab.select(tab.panes[index].view);
        return switch_tab(active_tab_);
    }
}

static PaneSlot split_slot(PaneSlot &first, bool columns) {
    PaneSlot second{first.path + (columns ? 'R' : 'B') + char(50)};
    first.path += columns ? 'L' : 'T';
    first.path += char(50);
    return second;
}

void TerminalTabs::split_pane(bool columns) {
    if (tabs_.empty() || closing_window_ || waiting_preferences_ || dialog_->is_visible() || session_busy()) return;
    auto source = current();
    if (source->closing()) return;
    auto &tab = tabs_[active_tab_];
    auto it = std::find_if(tab.panes.begin(), tab.panes.end(), [&](const Pane &p) { return p.view == source; });
    if (it->slot.path.size() >= 2 * max_depth || all_panes().size() >= max_tabs)
        return session_notice(msg("Pane limit reached."));
    if ((columns ? source->width() : source->height()) < ui_px(columns ? 240 : 120))
        return session_notice(msg("Enlarge the terminal before splitting this pane."));
    SessionDirectory dir{source->working_directory()};
    if (dir.path.empty()) dir.path = home_directory();
    auto error = prepare_directory(dir);
    if (!error.empty()) return launch_error(diagnostic(error));
    auto view = std::make_shared<TerminalWidget>();
    dir.failed = true;
    dir.slot = split_slot(it->slot, columns);
    shell_dirs_[view.get()] = std::move(dir);
    retry_options_[view.get()] = {};
    attach_tab(view, true);
    launch_saved(view);
}

void TerminalTabs::arrange_panes() {
    dividers_.clear();
    for (auto &tab : tabs_) for (auto &[view, slot] : tab.panes) {
        Rect box{0, tab_bar_rect_.height, width(), std::max(0, height() - tab_bar_rect_.height)};
        for (size_t d = 0; d < slot.path.size(); d += 2) {
            char side = slot.path[d];
            bool columns = side == 'L' || side == 'R';
            bool second = side == 'R' || side == 'B';
            int &extent = columns ? box.width : box.height;
            int &start = columns ? box.x : box.y;
            int gap = std::min(ui_px(6), extent / 3);
            int space = extent - gap;
            int minimum = std::min(space / 2, ui_px(columns ? 100 : 50));
            int cut = std::clamp(space * slot.path[d + 1] / 100, minimum, space - minimum);
            if (&tab == &tabs_[active_tab_] && second && PaneSlot{slot.path.substr(d + 2)}.first()) {
                Rect line = box;
                (columns ? line.x : line.y) += cut;
                (columns ? line.width : line.height) = gap;
                dividers_.push_back({line, box, slot.path.substr(0, d), columns});
            }
            if (second) start += cut + gap;
            extent = second ? space - cut : cut;
        }
        if (!slot.path.empty() && box.width > 4 && box.height > 4) box = box.shrunk_by({2});
        view->arrange(box);
    }
}

bool TerminalTabs::tab_bar_visible(bool adding) const {
    const auto &mode = TerminalProfiles::instance().current().tab_mode;
    return mode == "always" || (mode == "multiple" && tabs_.size() + adding > 1);
}

void TerminalTabs::arrange(Rect bounds) {
    cancel_drag();
    Widget::arrange(bounds);
    int top = tab_bar_visible() ? ui_px(36) : 0;
    tab_bar_rect_ = {0, 0, width(), top};
    layout_tabs(true);
    arrange_panes();
    dialog_->arrange({0, 0, width(), height()});
    if (repairs_) repairs_->arrange({0, 0, width(), height()});
    // Use the empty message area of the rename dialog.
    int input_w = std::max(1, std::min(width() - ui_px(24), ui_px(460)) - ui_px(40));
    int input_h = ThemeManager::instance().control_height();
    name_input_->arrange({(width() - input_w) / 2, (height() - input_h) / 2, input_w, input_h});
    if (sessions_->is_visible()) sessions_->set_selected(sessions_->selected());
    update_hints();
}

void TerminalTabs::update_hints() {
    if (tabs_.empty()) return;
    auto &tab = *current();
    auto chrome = tab.chrome_size();
    chrome.height += tab_bar_rect_.height;
    int w = tab.cell_width(), h = tab.cell_height();
    X11Backend::instance().set_window_size_hints(window_.backend_handle(), chrome, {w, h},
        {chrome.width + 24 * w, chrome.height + 6 * h});
}

void TerminalTabs::sync_window_title() {
    if (tabs_.empty()) return;
    if (sessions_->is_visible()) refresh_sessions();
    auto title = tab_caption(*current()).text();
    window_.set_title(title.empty() ? "SzponTerm" : title + " — SzponTerm");
    update(tab_bar_rect_);
}

void TerminalTabs::rename_tab(Tab tab) {
    if (closing_window_ || dialog_->is_visible() || tab->closing() || tab->parent() != this) return;
    cancel_drag();
    hide_sessions();
    if (auto *focus = window_.focused_widget()) previous_focus_ = focus->weak_from_this();
    editing_ = tab;
    set_input_hint(msg("Automatic title"));
    auto it = names_.find(tab.get());
    name_input_->set_text(it == names_.end() ? "" : it->second);
    name_input_->set_visible(true);
    // DialogPanel dismisses (and clears editing_) before invoking either action.
    dialog_->present(msg("Rename Tab"), "", msg("Save"), [this, weak = editing_] {
        apply_name(weak.lock(), name_input_->text());
    }, msg("Auto"), [this, weak = editing_] { apply_name(weak.lock(), {}); });
    name_input_->set_focus();
}

void TerminalTabs::apply_name(Tab tab, std::string name) {
    if (!tab || tab->parent() != this || tab->closing() || closing_window_) return;
    if (!valid_name(name)) return session_notice(msg("Use a single-line UTF-8 name of at most 255 bytes."));
    if (name.find_first_not_of(' ') == std::string::npos) names_.erase(tab.get());
    else names_[tab.get()] = std::move(name);
    sync_window_title();
}

bool TerminalTabs::viewing(const TerminalWidget *tab) const {
    return window_.is_focused() && window_.is_visible() && !dialog_->is_visible() &&
           !tabs_.empty() && current().get() == tab && tab->is_visible();
}

void TerminalTabs::set_window_attention(bool requested) {
    if (attention_requested_ == requested) return;
    auto &backend = X11Backend::instance();
    auto *display = backend.display();
    auto *data = static_cast<X11WindowData *>(window_.backend_handle());
    if (!display || !backend.root_window() || !data || !data->x_win) return;
    if (!state_atom_) state_atom_ = XInternAtom(display, "_NET_WM_STATE", False);
    if (!attention_atom_) attention_atom_ = XInternAtom(display, "_NET_WM_STATE_DEMANDS_ATTENTION", False);
    if (!state_atom_ || !attention_atom_) return;

    XEvent event{};
    auto &message = event.xclient;
    message.type = ClientMessage;
    message.display = display;
    message.window = data->x_win;
    message.message_type = state_atom_;
    message.format = 32;
    message.data.l[0] = requested ? 1 : 0; // EWMH ADD / REMOVE, never TOGGLE.
    message.data.l[1] = attention_atom_;
    message.data.l[3] = 1; // Application, not a pager.
    if (XSendEvent(display, backend.root_window(), False,
                   SubstructureRedirectMask | SubstructureNotifyMask, &event)) {
        attention_requested_ = requested;
        XFlush(display);
    }
}

void TerminalTabs::sync_attention() {
    if (!window_.is_focused()) cancel_drag();
    if (!tabs_.empty() && viewing(current().get()) && unread_bells_.erase(current().get())) {
        update(tab_bar_rect_);
        if (sessions_->is_visible()) refresh_sessions();
    }
    set_window_attention(!closing_window_ && !window_.is_focused() && !unread_bells_.empty());
}

void TerminalTabs::launch_error(const PromptText &message) {
    std::fprintf(stderr, "szponterm: %s\n", message.text().c_str());
    if (closing_window_ || dialog_->is_visible()) return;
    cancel_drag();
    if (auto *focus = window_.focused_widget()) previous_focus_ = focus->weak_from_this();
    else previous_focus_.reset();
    add_child(dialog_);
    dialog_->arrange({0, 0, width(), height()});
    dialog_->present(msg("Could not start terminal"), message, tabs_.empty() ? msg("Close") : msg("OK"), {});
}

void TerminalTabs::session_notice(const PromptText &message) {
    if (auto *focus = window_.focused_widget()) previous_focus_ = focus->weak_from_this();
    dialog_->present(msg("Terminal session"), message, msg("OK"), {});
}

bool TerminalTabs::session_busy() const {
    for (const auto &entry : workspace_.windows) {
        auto *owner = entry.first;
        if (owner->write_ || owner->pending_ || owner->scanning_ || owner->launching_ || !owner->restore_dirs_.empty() || !owner->reopening_.empty() ||
            (owner != this && owner->dialog_->is_visible())) return true;
    }
    return false;
}

void TerminalTabs::restore_session(const std::string &title, const std::string &set, bool startup,
                                   const std::string &merge_payload) {
    if (workspace_.isolated || closing_window_ || dialog_->is_visible() || session_busy()) return;
    hide_sessions();
    auto job = std::make_shared<SessionWrite>();
    job->task = SessionWrite::Task::Restore;
    job->title = title;
    job->key = set;
    job->startup = startup;
    job->encoded = merge_payload;
    job->restore.joining = !merge_payload.empty();
    if (!job->restore.joining) return recover_restore(job);
    run_session_job(job);
}

void TerminalTabs::recover_restore(Job job) {
    auto op = workspace_.restore;
    if (!op) {
        op = std::make_shared<RestoreOperation>();
        if (!op->acquire()) {
            add_child(dialog_);
            dialog_->arrange({0, 0, width(), height()});
            dialog_->present(msg("Restore unavailable"), msg("Another terminal owns recovery or its journal cannot be read.\nNo saved layout will be replaced."),
                msg("Retry"), [this, job] { recover_restore(job); }, tabs_.empty() ? msg("New shell") : msg("Back"),
                [this, job] { if (tabs_.empty()) add_tab({}, job->title); });
            return;
        }
    }
    job->interrupted = op->revision.filesystem || op->bound;
    if (job->interrupted) {
        // An interrupted manual open may differ from the startup choice.
        job->key = op->log.key;
        job->encoded.clear();
    } else if (job->recovery_only) return session_notice(msg("There is no interrupted restore."));
    job->operation = op;
    run_session_job(job);
}

void TerminalTabs::review_restore(Job job) {
    auto op = job->operation;
    const auto &log = op->log;
    bool available = job->result == Publication::Saved && !job->layouts.empty();
    bool changed = !available || job->encoded != log.source;
    std::vector<ListEntry> entries{
        {tr("Resume missing and ended panes"), changed ? tr("Revision changed · restart required") : tr("Keep running PTYs"), {}},
        {tr("Repair locations…"), changed ? tr("Review the new set first") : tr("Map missing folders before retry"), {}},
        {tr("Start over"), available ? tr("Use current saved locations") : tr("Set unavailable"), {}},
        {tr("Abandon restore"), tr("Keep open terminals and the saved layout"), {}},
        {tr("Set: ") + (log.key.empty() ? std::string(tr("Last session")) : log.key), changed ? tr("Changed or unavailable") : tr("Interrupted"), {}}
    };
    Layouts original;
    if (!decode_layout(log.source, original)) return launch_error(msg("Cannot read the original restore layout."));
    size_t done = 0, uncertain = 0, missing = 0;
    for (size_t i = 0; i < log.windows.size(); ++i) {
        auto &w = log.windows[i];
        auto label = tr("Window ") + std::to_string(i+1);
        TerminalTabs *owner = nullptr;
        for (auto &[t, window] : workspace_.windows)
            if (t->restore_operation_.lock() == op && t->restore_window_ == w.id && !t->closing_window_) owner = t;
        entries.push_back({label, owner ? tr("Open window") : w.state == WindowState::Creating ? tr("Uncertain") :
                           w.state == WindowState::Failed ? tr("Creation failed") : tr("Missing"), {}});
        size_t tab = 0, pane = 0;
        for (size_t j = 0; j < w.panes.size(); ++j) {
            auto &p = w.panes[j];
            auto &source = original[i].dirs[j];
            if (p.id == p.tab) { ++tab; pane = 0; }
            bool live = false;
            if (owner) for (const auto &[view, dir] : owner->shell_dirs_)
                if (dir.id == p.id && !dir.failed && view->transcript_source()) live = true;
            std::string state;
            if (live) { ++done; state = tr("Complete · running"); }
            else if (p.state == PaneState::Starting) { ++uncertain; state = tr("Uncertain · retry"); }
            else {
                ++missing;
                switch (p.state) {
                case PaneState::Confirmed: state = tr("Confirmed · no longer running"); break;
                case PaneState::Skipped: state = tr("Skipped"); break;
                case PaneState::Rejected: state = tr("Directory rejected"); break;
                case PaneState::Failed: state = tr("PTY failed"); break;
                case PaneState::Ended: state = tr("Ended"); break;
                default: state = tr("Missing"); break;
                }
            }
            auto slot = tr("  Tab ") + std::to_string(tab) + tr(" · Pane ") + std::to_string(++pane);
            if (original[i].active == j) slot += tr(" · Active");
            if (!source.name.empty()) slot += " · " + source.name;
            entries.push_back({slot, state, {}});
            if (!p.detail.empty()) entries.push_back({"    " + reason_text(p.detail), {}, {}});
            const auto &folder = p.folder.empty() ? source.path : p.folder;
            if (valid_name(folder)) entries.push_back({"    " + folder, {}, {}});
        }
    }
    entries.insert(entries.begin()+5, {std::to_string(done) + tr(" running · ") + std::to_string(uncertain) +
                   tr(" uncertain · ") + std::to_string(missing) + tr(" missing"), {}, {}});
    job->reviewing_restore = true;
    review_directories(job);
    repairs_->set_entries(std::move(entries));
    repairs_->set_selected(changed ? 2 : 0);
}

void TerminalTabs::repair_restore(Job job) {
    auto &op = *job->operation;
    auto source = job->layouts;
    // Apply only approved mappings belonging to this exact source. Inspect
    // them again, including the directory generation, after a reboot.
    if (!job->restart) for (auto &w : source) for (auto &d : w.dirs) {
        auto *p = op.log.find(w.id, d.id);
        if (p && !p->folder.empty()) { d.path = p->folder; d.identity = p->identity; }
    }
    job->restore = {};
    auto &plan = job->restore;
    plan.inspect(source);
    auto live = [&](size_t w, size_t t) {
        for (auto &[owner, window] : workspace_.windows) {
            if (owner->restore_operation_.lock() != job->operation || owner->restore_window_ != source[w].id) continue;
            for (auto &[view, dir] : owner->shell_dirs_)
                if (dir.id == source[w].dirs[t].id && !dir.failed && view->transcript_source()) return true;
        }
        return false;
    };
    plan.repairs.erase(std::remove_if(plan.repairs.begin(), plan.repairs.end(), [&](const auto &row) {
        return live(row.window, row.tab);
    }), plan.repairs.end());
    if (!job->resume && !job->restart) {
        for (size_t w = 0; w < source.size(); ++w) for (size_t t = 0; t < source[w].dirs.size(); ++t) {
            auto &dir = plan.windows[w].dirs[t];
            if (dir.failed || live(w, t)) continue;
            plan.repairs.push_back({w, t, "Available", dir, {}, true});
            dir.failed = true;
        }
    }
    if (!plan.repairs.empty()) return review_directories(job);
    plan.approve();
    run_session_job(job);
}

void TerminalTabs::review_directories(Job job, int selected) {
    bool importing = job->edit == SessionWrite::Edit::Preview;
    bool joining = job->restore.joining;
    if (!dialog_->is_visible()) {
        add_child(dialog_);
        dialog_->arrange({0, 0, width(), height()});
        dialog_->present(job->reviewing_restore ? msg("Interrupted restore") : job->closed_repair ? msg("Repair closed tabs") : joining ? msg("Merge into this window") :
                         job->browsing_versions ? msg("Restore #") + std::to_string(job->catalog.history.size() - job->revision) +
                             " · " + job->catalog.history[job->revision].name :
                         importing ? msg("Import session set") : msg("Unavailable directories"), "", msg("Cancel"), {});
    }
    repair_job_ = job;
    if (job->reviewing_restore) {
        repairs_->arrange({0, 0, width(), height()});
        repairs_->set_visible(true);
        repairs_->set_focus();
        return;
    }
    const auto &plan = job->restore;
    size_t count = std::count_if(plan.repairs.begin(), plan.repairs.end(),
                                 [](const auto &row) { return row.selected; });
    std::vector<ListEntry> entries{
        {tr("Map folder prefix…"), std::to_string(plan.repairs.size()) + tr(" panes to review"), {}},
        {tr("Open session"), std::to_string(count) + tr(" mapped, ") +
            std::to_string(plan.repairs.size() - count) + tr(" Retry"), {}},
        {job->operation ? tr("Pause restore") : tr("Cancel restore"), plan.base.empty() ? tr("Enter on a pane maps its folder") : tr("Enter on a pane toggles its mapping"), {}}
    };
    repair_rows_.clear();
    if (job->closed_repair) {
        entries = {
            {tr("Map folder prefix…"), std::to_string(plan.repairs.size()) + tr(" unavailable panes"), {}},
            {tr("Save mappings and select ready tabs"), std::to_string(count) + tr(" mapped"), {}},
            {tr("Back to history"), tr("Enter toggles a pane · Esc cancels"), {}}
        };
    } else if (joining) {
        entries = {
            {tr("Add selected to this window"), std::to_string(count) + tr(" selected · ") + job->key, {}},
            {tr("Skip open tabs"), tr("Enter on an open tab adds a copy"), {}},
            {tr("Cancel merge"), plan.profile.shell + tr(" · single pane"), {}}
        };
    } else if (job->browsing_versions) {
        entries = {
            {tr("Restore as…  ") + job->key, job->catalog.sets.count(job->key) ? tr("Name conflict") : tr("New set"), {}},
            {tr("Save restored set…"), std::to_string(count) + tr(" of ") + std::to_string(plan.repairs.size()) + tr(" panes ready"), {}},
            {tr("Map missing folder prefix…"), tr("Enter on a pane maps its folder"), {}}
        };
    } else if (importing) {
        entries = {
            {tr("Rename…  ") + job->key, job->catalog.sets.count(job->key) ? tr("Name conflict") : "", {}},
            {tr("Import selected tabs"), std::to_string(count) + tr(" selected, ") +
                std::to_string(plan.repairs.size() - count) + tr(" skipped"), {}},
            {tr("Merge into this window…"), tr("Review without saving a set · Esc cancels"), {}}
        };
    }
    // Keep the distinguishing tail of deep paths visible, and make every
    // continuation line toggle the same slot as its header.
    size_t columns = std::max(12, (width() - ui_px(72)) / ui_px(13));
    auto append_path = [&](std::string label, const std::string &path) {
        if (!valid_name(path) && !(importing && path.size() == max_directory + 1 && path.front() == '~')) {
            entries.push_back({label + tr("Invalid path text"), {}, {}});
            return;
        }
        for (size_t start = 0; start < path.size();) {
            size_t end = std::min(path.size(), start + columns);
            while (end < path.size() && Utf8::continuation(path[end])) --end;
            entries.push_back({label + path.substr(start, end - start), {}, {}});
            label = "    ";
            start = end;
        }
    };
    for (size_t i = 0; i < plan.repairs.size(); ++i) {
        const auto &row = plan.repairs[i];
        const auto &window = (importing || joining || job->closed_repair || job->operation ? plan.windows : job->layouts)[row.window];
        const auto &dir = window.dirs[row.tab];
        size_t tab = 0, pane = 0;
        for (size_t j = 0; j <= row.tab; ++j) {
            if (window.dirs[j].slot.first()) { ++tab; pane = 0; }
            ++pane;
        }
        auto slot = tr("Window ") + std::to_string(row.window + 1) + tr(" · Tab ") + std::to_string(tab);
        if (job->closed_repair) {
            const auto &entry = job->closed_repair->snapshot.entries[row.window];
            slot = tr("Closed #") + std::to_string(entry.id) + tr(" · Tab ") + std::to_string(entry.position + 1);
        }
        if (!dir.slot.path.empty()) slot += tr(" · Pane ") + std::to_string(pane);
        if (importing && window.active == row.tab) slot += tr(" · Active");
        if (!dir.name.empty()) slot += " · " + dir.name;
        bool mapped = joining || importing || !plan.base.empty() || !row.target.path.empty();
        if (mapped) slot.insert(0, row.selected ? "[x] " : importing || row.error.empty() ? "[ ] " : tr("Retry · "));
        auto status = reason_text(mapped && !row.error.empty() ? row.error : row.reason);
        if (job->closed_repair && mapped && row.error.empty()) {
            const auto &old = dir.identity;
            const auto &now = row.target.identity;
            status = old.filesystem == now.filesystem && old.inode == now.inode && old.generation == now.generation
                ? tr("Ready · same directory") : tr("Ready · new identity");
        }
        if (joining && row.error.empty()) status = row.equivalent ? (row.duplicate ? tr("Add copy") : tr("Already open")) : tr("Missing");
        entries.push_back({slot, status, {}});
        if (joining && !row.failure.empty()) entries.push_back({tr("Failed: ") + reason_text(row.failure), {}, {}});
        append_path(tr("From: "), dir.path);
        if (mapped && (!joining || row.target.path != dir.path)) append_path(tr("To: "), row.target.path);
        repair_rows_.resize(entries.size() - 3, i);
    }
    repairs_->arrange({0, 0, width(), height()});
    repairs_->set_entries(std::move(entries), selected != 0);
    repairs_->set_selected(selected);
    repairs_->set_visible(true);
    repairs_->set_focus();
}

void TerminalTabs::select_repair(int index) {
    auto job = repair_job_;
    if (!job || index < 0) return;
    auto &plan = job->restore;
    if (job->reviewing_restore) {
        if (index > 3) return;
        auto op = job->operation;
        bool available = job->result == Publication::Saved && !job->layouts.empty();
        bool changed = !available || op->log.source != job->encoded;
        if (index < 2 && changed) return;
        if (index == 2 && !available) return;
        dialog_->dismiss();
        job->reviewing_restore = false;
        if (index == 3) {
            dialog_->present(msg("Abandon interrupted restore?"), msg("Open terminals stay open. The saved layout is kept."), msg("Abandon"),
                [this, job, op] {
                    if (session_busy() || (op->bound && workspace_.restore != op))
                        return launch_error(msg("Restore activity changed. Reopen recovery to review."));
                    if (!op->erase()) return launch_error(msg("Cannot remove the reviewed restore journal."));
                    if (workspace_.restore == op) workspace_.restore.reset();
                    if (tabs_.empty()) add_tab({}, job->title);
                }, msg("Back"), [this, job] { review_restore(job); });
            return;
        }
        job->restart = index == 2;
        job->resume = index == 0;
        if (job->restart) {
            if (changed && op->bound) {
                for (auto &[owner, window] : workspace_.windows) if (owner->restore_operation_.lock() == op)
                    return launch_error(msg("Close the old restore windows or abandon that operation first."));
                workspace_.restore.reset();
                op->bound = false;
                op->group.reset();
            }
            return dialog_->present(msg("Start over?"), msg("Use the current saved layout and discard folder mappings.\nRunning panes will be kept."),
                msg("Start over"), [this, job] { repair_restore(job); }, msg("Back"), [this, job] { review_restore(job); });
        }
        return repair_restore(job);
    }
    if (plan.joining) {
        if (index >= 3) {
            if (size_t(index - 3) >= repair_rows_.size()) return;
            auto &row = plan.repairs[repair_rows_[index - 3]];
            if (!row.error.empty()) {
                dialog_->dismiss();
                if (job->edit != SessionWrite::Edit::Preview)
                    return dialog_->present(msg("Map unavailable folder"), diagnostic(row.error), msg("This tab"),
                        [this, job, index] { edit_import(job, index); }, msg("Folder prefix"),
                        [this, job] { prompt_prefix(job, false); });
                return edit_import(job, index);
            }
            row.selected = !row.selected;
            row.duplicate = row.equivalent && row.selected;
            return review_directories(job, index);
        }
        if (index == 1) {
            for (auto &row : plan.repairs) if (row.equivalent) row.selected = row.duplicate = false;
            return review_merge(job, false);
        }
        dialog_->dismiss();
        if (index == 2) return;
        plan.approved = true;
        if (job->edit == SessionWrite::Edit::Preview) return apply_restore(job);
        return run_session_job(job);
    }
    if (job->edit == SessionWrite::Edit::Preview) {
        if (index >= 3 && size_t(index - 3) >= repair_rows_.size()) return;
        dialog_->dismiss();
        if (job->browsing_versions && index == 2) return prompt_prefix(job, false);
        if (index == 1) return import_set(job);
        if (index == 2) return review_merge(job, true);
        return edit_import(job, index);
    }
    if (index >= 3) {
        if (size_t(index - 3) >= repair_rows_.size()) return;
        size_t slot = repair_rows_[index - 3];
        if (job->operation && (plan.base.empty() || !plan.repairs[slot].error.empty())) {
            if (plan.repairs[slot].target.path.empty()) plan.repairs[slot].error = plan.repairs[slot].reason;
            dialog_->dismiss();
            return edit_import(job, index);
        }
        if (plan.base.empty()) return;
        if (!plan.repairs[slot].error.empty()) return;
        plan.repairs[slot].selected = !plan.repairs[slot].selected;
        return review_directories(job, index);
    }
    if (job->closed_repair && index == 1 && std::none_of(plan.repairs.begin(), plan.repairs.end(),
            [](const auto &row) { return row.selected; })) return;
    dialog_->dismiss();
    if (index == 0) return prompt_prefix(job, false);
    if (index == 2 && job->operation && tabs_.empty()) return add_tab({}, job->title);
    if (job->closed_repair) {
        if (index == 2) return show_history();
        auto save = job->closed_repair;
        save->plan = std::move(plan);
        save->complete = [weak = weak_from_this()](HistoryOperation &result) {
            auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
            if (!self || self->closing_window_ || self->dialog_->is_visible() || self->session_busy()) return;
            if (result.success) self->marked_ = std::move(result.choices);
            if (result.success && !result.skipped) return self->show_history();
            self->dialog_->present(msg("Closed tab repair"), result.success ?
                msg("Saved verified folders. Changed or incomplete tabs were not selected.") :
                msg("Could not confirm the mappings. Review the folders and history again."),
                msg("Review"), [weak] {
                    if (auto owner = std::dynamic_pointer_cast<TerminalTabs>(weak.lock())) owner->show_history();
                });
        };
        return queue_history(std::move(save));
    }
    if (index == 1) {
        plan.approve();
        run_session_job(job);
    }
}

void TerminalTabs::prompt_prefix(Job job, bool destination) {
    auto &plan = job->restore;
    set_input_hint(destination ? msg("New absolute base directory") : msg("Old absolute folder prefix"));
    name_input_->set_text(destination ? plan.base : plan.prefix);
    name_input_->set_visible(true);
    submit_input_ = [this, job, destination](std::string path) {
        auto &plan = job->restore;
        while (path.size() > 1 && path.back() == '/') path.pop_back();
        auto invalid = [this, job, destination](PromptText message) {
            dialog_->present(msg("Cannot map folders"), std::move(message), msg("Edit"),
                [this, job, destination] { prompt_prefix(job, destination); }, msg("Review"),
                [this, job] { review_directories(job); });
        };
        if (!clean_path(path)) return invalid(msg("Use an absolute path without . or .. components."));
        if (!destination) {
            if (std::none_of(plan.repairs.begin(), plan.repairs.end(), [&](const auto &row) {
                if ((plan.joining || job->browsing_versions) && row.error.empty()) return false;
                const auto &source = (job->closed_repair || job->operation ? plan.windows : job->layouts)[row.window].dirs[row.tab].path;
                return clean_path(source) && under_prefix(source, path);
            })) return invalid(msg("No unavailable tabs match this folder prefix."));
            plan.prefix = path;
            plan.base.clear();
            if (!plan.joining && !job->browsing_versions) for (auto &row : plan.repairs) row.selected = false;
            return prompt_prefix(job, true);
        }
        SessionDirectory root{path};
        auto error = prepare_directory(root);
        if (!error.empty()) return invalid(diagnostic(error));
        if (!clean_path(root.path)) return invalid(msg("Invalid resolved folder name."));
        if (job->closed_repair) job->closed_repair->root = root;
        plan.preview(root, job->browsing_versions);
        if (plan.joining) return review_merge(job, false);
        review_directories(job);
    };
    dialog_->present(destination ? msg("New base directory") : msg("Old folder prefix"), "",
        destination ? msg("Preview") : msg("Next"), [this, submit = submit_input_] { submit(name_input_->text()); },
        msg("Back"), [this, job] { review_directories(job); });
    name_input_->set_focus();
}

void TerminalTabs::apply_restore(Job job) {
    if (job->restore.approved && job->result != Publication::Saved)
        return launch_error(msg("The saved session changed or could not be verified. Reopen it to review."));
    if (job->result == Publication::Conflict) {
        dialog_->present(msg("Session set conflict"), msg("The reviewed set changed. Reopen the list to review."),
                         msg("Reload"), [this] { manage_sets(); });
        return;
    }
    bool loaded = job->result == Publication::Saved;
    if (job->restore.joining) {
        if (!loaded) return session_notice(msg("Cannot read the saved set."));
        return review_merge(job, !job->restore.approved);
    }
    if (!job->restore.approved && job->interrupted)
        return review_restore(job);
    if (loaded && !job->restore.approved && !job->restore.repairs.empty()) {
        auto op = job->operation;
        op->log = op->plan(job->key, job->encoded, job->restore);
        if (!op->matches_disk() || !op->checkpoint())
            return launch_error(msg("Cannot checkpoint the folder review. Reopen the saved layout."));
        return review_directories(job);
    }
    if (job->operation && job->operation->bound) return start_restore(job);
    // Manual opens are copies. Never rebind a running window or its
    // automatic save target, even when only some new windows can start.
    std::shared_ptr<SessionSet> group;
    if (job->named_restore || !tabs_.empty()) {
        if (!loaded || job->layouts.empty()) {
            if (tabs_.empty() && job->key.empty()) {
                std::fprintf(stderr, "szponterm: session sets unavailable; starting a fresh shell\n");
                return add_tab({}, job->title);
            }
            if (tabs_.empty()) return launch_error(msg("Cannot open the requested session set."));
            return session_notice(loaded ? msg("No saved tabs.") : msg("Cannot read the saved session."));
        }
        group = std::make_shared<SessionSet>();
        group->name = job->key;
        group->saved = job->encoded;
        group->baseline = job->layouts;
    } else {
        // An unreadable profile is never an approved replacement target.
        workspace_.version = loaded ? job->version : file_version_t{};
        workspace_.directory = job->directory;
        workspace_.baseline = job->layouts;
        workspace_.needs_merge = false;
        workspace_.unreadable = !loaded;
        workspace_.save_on_close = !job->disk_only;
        if (!loaded || job->layouts.empty()) return add_tab({}, job->title);
    }
    job->operation->group = group;
    start_restore(job);
}

void TerminalTabs::start_restore(Job job) {
    auto op = job->operation;
    auto group = op->group;
    if (session_busy() || closing_window_) return launch_error(msg("Finish other terminal operations before resuming."));
    if (!op->bound && workspace_.restore && workspace_.restore != op) return launch_error(msg("Another restore is active."));
    if (op->bound && workspace_.restore != op) return launch_error(msg("Restore already finished. Reopen the session."));
    std::map<uint64_t, TerminalTabs *> owners;
    for (auto &[owner, window] : workspace_.windows) if (owner->restore_operation_.lock() == op) {
        if (owner->closing_window_ || !owner->checking_history_.empty()) return launch_error(msg("Wait for closing panes before resuming."));
        for (auto &view : owner->all_panes()) if (view->closing() || view->export_pending())
            return launch_error(msg("Finish closing or exporting panes before resuming."));
        owners[owner->restore_window_] = owner;
    }
    auto next = op->plan(job->key, job->encoded, job->restore);
    for (auto &window : next.windows) {
        auto *owner = owners[window.id];
        if (!owner) continue;
        for (auto &pane : window.panes) for (const auto &[view, saved] : owner->shell_dirs_) {
            if (saved.id != pane.id || saved.failed || !view->transcript_source()) continue;
            if (auto *old = op->log.find(window.id, pane.id)) pane = *old;
            pane.state = PaneState::Confirmed;
            pane.detail.clear();
        }
    }
    auto previous = std::move(op->log);
    op->log = std::move(next);
    if (!op->matches_disk() || !op->checkpoint()) {
        op->log = std::move(previous);
        if (!group) workspace_.partial_restore = true;
        return launch_error(msg("Saved layout changed or restore journal could not be synced. Reopen to review."));
    }
    workspace_.restore = op;
    if (group) group->incomplete = true;
    else workspace_.partial_restore = true;
    // Reserve every ID before any window can create an unrelated tab.
    LayoutIds &pool = group ? static_cast<LayoutIds &>(*group) : workspace_.ids;
    if (!op->bound) for (auto &layout : job->restore.windows) {
        pool.used_ids.insert(layout.id);
        for (auto &dir : layout.dirs) pool.used_ids.insert(dir.id);
    }
    workspace_.next_order = std::max<uint64_t>(workspace_.next_order, op->log.windows.size());
    op->bound = op->dispatching = true;
    bool reuse = tabs_.empty();
    bool failed = false;
    for (size_t i = 0; i < op->log.windows.size(); ++i) {
        auto &window = op->log.windows[i];
        auto &layout = job->restore.windows[i];
        auto *dest = owners[layout.id];
        if (!dest) {
            window.state = WindowState::Creating;
            if (!op->checkpoint()) { failed = true; break; }
            dest = reuse ? this : workspace_.create();
            reuse = false;
        }
        if (!dest) {
            window.state = WindowState::Failed;
            op->checkpoint();
            failed = true;
            continue;
        }
        window.state = WindowState::Open;
        dest->set_ = group;
        dest->restore_operation_ = op;
        dest->restore_window_ = layout.id;
        dest->window_order_ = i;
        dest->resume_layout(std::move(layout), dest == this ? job->title : std::string{});
    }
    op->dispatching = false;
    if (!op->checkpoint() || failed) launch_error(msg("Incomplete restore. Check disk space and use Resume interrupted restore."));
    settle_restore();
}

void TerminalTabs::review_merge(Job job, bool initial) {
    auto &plan = job->restore;
    plan.joining = true;
    auto &profiles = TerminalProfiles::instance();
    profiles.refresh();
    bool changed = !(plan.profile == profiles.current());
    plan.profile = profiles.current();
    std::vector<MergeTab> live;
    for (auto &[owner, window] : workspace_.windows) {
        if (owner->closing_window_ || owner->set_ != set_) continue;
        for (auto &tab : owner->all_panes()) {
            auto shell = owner->shell_dirs_.find(tab.get());
            if (tab->closing() || tab->finished() || shell == owner->shell_dirs_.end() || shell->second.failed) continue;
            auto dir = shell->second;
            auto cwd = tab->working_directory();
            if (cwd.empty() || dir.launch_shell.empty()) continue;
            if (cwd != dir.path) {
                dir.path = std::move(cwd);
                dir.identity = {};
            }
            if (check_directory(dir) != Location::Ready) continue;
            live.push_back({plan.profile, {dir.identity}});
            live.back().profile.shell = dir.launch_shell;
        }
    }
    if (compare_merge(plan, std::move(live), initial)) changed = true;
    bool launch = plan.approved && !changed;
    plan.approved = false;
    if (!launch) return review_directories(job);
    auto layouts = selected_layouts(plan, &plan.launch_rows);
    if (layouts.empty()) return dialog_->present(msg("No tabs selected"), msg("Select a tab or map a folder first."),
        msg("Review"), [this, job] { review_directories(job); });
    if (session_busy() || closing_window_) return session_notice(msg("Session busy. Reopen the merge review."));
    merging_ = job;
    merge_new_tab_ = true;
    restore_index_ = 0;
    for (auto &layout : layouts) for (auto &dir : layout.dirs)
        restore_dirs_.push_back({std::move(dir), {}});
    restore_next();
}

void TerminalTabs::merge_next() {
    auto &plan = merging_->restore;
    while (restore_index_ < restore_dirs_.size()) {
        auto &row = plan.repairs[plan.launch_rows[restore_index_]];
        auto &dir = restore_dirs_[restore_index_++].directory;
        if (dir.slot.first() && !merge_new_tab_) {
            tabs_.back().collapse();
            merge_new_tab_ = true;
        }
        size_t total = 0;
        for (const auto &[owner, window] : workspace_.windows)
            if (!owner->closing_window_ && owner->set_ == set_)
                total += owner->all_panes().size() + bool(owner->pending_);
        if (!set_) for (const auto &layout : workspace_.closed) total += layout.dirs.size();
        TerminalProfiles::instance().refresh();
        if (total >= max_tabs) row.failure = "Session limit: 128 tabs";
        else if (!(TerminalProfiles::instance().current() == plan.profile)) row.failure = "Terminal profile changed";
        else row.failure = prepare_directory(dir);
        if (row.failure.empty()) return start_tab({}, {}, std::move(dir));
    }
    if (!merge_new_tab_) tabs_.back().collapse();
    restore_dirs_.clear();
    arrange(bounds());
    update();
    std::vector<DirectoryRepair> failed;
    size_t added = 0;
    for (auto slot : plan.launch_rows) if (plan.repairs[slot].failure.empty()) ++added;
    // A retry can cover only part of the report. Keep unresolved rows that
    // still need a mapping or that the user deferred this time.
    for (auto &row : plan.repairs)
        if (!row.failure.empty()) failed.push_back(std::move(row));
    plan.launch_rows.clear();
    plan.repairs = std::move(failed);
    merge_report_ = plan.repairs.empty() ? nullptr : merging_;
    merging_.reset();
    if (close_after_spawn_) {
        close_after_spawn_ = false;
        return close_window();
    }
    if (merge_report_) dialog_->present(msg("Merge incomplete"), std::to_string(added) + msg(" added, ") +
        std::to_string(plan.repairs.size()) + msg(" failed.\nReview Failed Merge is available in the tab menu."),
        msg("Review failures"), [this] { retry_merge(); });
}

void TerminalTabs::retry_merge() {
    if (closing_window_ || dialog_->is_visible() || session_busy()) return;
    if (!merge_report_) return session_notice(msg("No failed tabs from the last merge."));
    // Edit a copy: cancelling a repair keeps the previous failure report.
    auto job = std::make_shared<SessionWrite>();
    job->task = merge_report_->task;
    job->edit = merge_report_->edit;
    job->key = merge_report_->key;
    job->encoded = merge_report_->encoded;
    job->named_restore = merge_report_->named_restore;
    job->result = Publication::Saved;
    job->restore = merge_report_->restore;
    job->layouts = job->restore.windows;
    review_merge(job, true);
}

void TerminalTabs::resume_layout(WindowLayout layout, const std::string &title) {
    if (!window_id_) window_id_ = layout.id;
    auto op = restore_operation_.lock();
    auto old = std::move(tabs_);
    tabs_.clear();
    std::map<uint64_t, Tab> known;
    for (auto &tab : old) for (auto &pane : tab.panes) {
        auto saved = shell_dirs_.find(pane.view.get());
        if (saved != shell_dirs_.end() && op->log.find(layout.id, saved->second.id))
            known[saved->second.id] = pane.view;
    }
    for (auto &dir : layout.dirs) {
        auto *pane = op->log.find(layout.id, dir.id);
        auto view = known[dir.id];
        auto error = dir.failed ? pane->detail : std::string{};
        if (dir.failed && error.empty()) error = "Directory not approved during restore";
        restore_dirs_.push_back({dir, {{}, title, std::move(error), true}, view});
    }
    failed_spawns_ = restore_index_ = 0;
    restore_active_ = layout.active;
    restored_active_.reset();
    // Rebuild saved tab trees before dispatch. Keep unrelated tabs and every
    // surviving widget (including its PTY and scrollback) in the same window.
    for (auto &request : restore_dirs_) {
        auto &dir = request.directory;
        auto view = request.existing;
        if (!view) view = std::make_shared<TerminalWidget>();
        bool live = request.existing && !shell_dirs_.at(view.get()).failed && view->transcript_source();
        if (!live) {
            shell_dirs_[view.get()] = dir;
            shell_dirs_[view.get()].failed = true;
            if (!request.existing && !dir.name.empty()) names_[view.get()] = dir.name;
            retry_options_[view.get()] = request.options;
        } else shell_dirs_.at(view.get()).slot = dir.slot;
        if (request.existing) adopt_tab(view, true);
        else attach_tab(view, true);
        request.existing = view;
    }
    for (auto &tab : old) {
        tab.panes.erase(std::remove_if(tab.panes.begin(), tab.panes.end(), [&](const auto &p) {
            auto dir = shell_dirs_.find(p.view.get());
            return dir != shell_dirs_.end() && op->log.find(layout.id, dir->second.id);
        }), tab.panes.end());
        if (tab.panes.empty()) continue;
        tab.collapse();
        tabs_.push_back(std::move(tab));
    }
    auto selected = restore_dirs_[restore_active_].existing;
    for (size_t i = 0; i < tabs_.size(); ++i) if (tabs_[i].contains(selected.get())) {
        tabs_[i].select(selected);
        switch_tab(int(i));
        break;
    }
    restore_next();
}

void TerminalTabs::open_directories(const std::vector<std::string> &paths,
                                    const std::vector<std::string> &command, const std::string &title) {
    if (closing_window_ || dialog_->is_visible() || write_ || pending_ || !restore_dirs_.empty() || !reopening_.empty()) return;
    if (paths.empty() || paths.size() > max_tabs || (!command.empty() && paths.size() != 1))
        return launch_error(msg("Invalid number of working directories."));
    // Pin the entire batch before the first child can change a later path.
    for (const auto &path : paths) {
        LaunchRequest request{{path}, {command, title}};
        request.options.error = prepare_directory(request.directory);
        restore_dirs_.push_back(std::move(request));
    }
    failed_spawns_ = restore_index_ = restore_active_ = 0;
    restored_active_.reset();
    restore_next();
}

void TerminalTabs::restore_next() {
    if (closing_window_ || dialog_->is_visible() || pending_ || restore_dirs_.empty()) return;
    if (merging_) return merge_next();
    const bool restoring = bool(restore_dirs_.front().existing);
    if (close_after_spawn_ && restoring) restore_index_ = restore_dirs_.size();
    while (restore_index_ < restore_dirs_.size()) {
        auto &request = restore_dirs_[restore_index_++];
        if (auto view = request.existing) {
            if (!shell_dirs_.at(view.get()).failed) continue;
            if (request.options.error.empty()) return launch_saved(view);
            ++failed_spawns_;
            view->set_start_notice(tr("Ctrl+Shift+R: Retry  ·  ") + reason_text(request.options.error) + ": " + request.directory.path);
            continue;
        }
        auto tab = std::make_shared<TerminalWidget>();
        auto &dir = request.directory;
        auto error = std::move(request.options.error);
        retry_options_[tab.get()] = std::move(request.options);
        if (!dir.name.empty()) names_[tab.get()] = std::move(dir.name);
        dir.failed = true;
        shell_dirs_[tab.get()] = std::move(dir);
        if (restored_active_.expired() || restore_index_ - 1 <= restore_active_) restored_active_ = tab;
        // Keep the slot even if the directory check or PTY startup fails.
        attach_tab(tab, true);
        return launch_saved(tab, std::move(error));
    }
    restore_dirs_.clear();
    if (restoring) {
        settle_restore();
        if (!close_after_spawn_ && failed_spawns_)
            session_notice(std::to_string(failed_spawns_) + msg(" panes need attention.\nUse Resume interrupted restore or Ctrl+Shift+R on a Retry pane."));
        if (close_after_spawn_) {
            close_after_spawn_ = false;
            close_window();
        }
        return;
    }
    auto selected = restored_active_.lock();
    auto it = std::find_if(tabs_.begin(), tabs_.end(), [&](const auto &t) { return t.contains(selected.get()); });
    if (it != tabs_.end()) it->select(selected);
    if (it != tabs_.end()) switch_tab(static_cast<int>(it - tabs_.begin()));
    if (failed_spawns_ == 1 && selected && retry_options_.count(selected.get())) retry_tab(selected);
    else if (failed_spawns_) session_notice(std::to_string(failed_spawns_) +
        msg(" launch failures. Select a [Retry] tab and press Ctrl+Shift+R."));
    if (close_after_spawn_ && !dialog_->is_visible()) {
        close_after_spawn_ = false;
        close_window();
    }
}

void TerminalTabs::settle_restore() {
    auto op = workspace_.restore;
    if (!op || !op->bound || op->dispatching) return;
    for (auto &[owner, window] : workspace_.windows)
        if (owner->restore_operation_.lock() == op && (owner->pending_ || !owner->restore_dirs_.empty() || owner->close_after_spawn_)) return;
    for (auto &w : op->log.windows) {
        TerminalTabs *owner = nullptr;
        for (auto &[t, window] : workspace_.windows)
            if (t->restore_operation_.lock() == op && t->restore_window_ == w.id && !t->closing_window_) owner = t;
        if (!owner) return;
        for (auto &p : w.panes) {
            bool live = false;
            for (auto &[view, dir] : owner->shell_dirs_)
                if (dir.id == p.id && !dir.failed && view->transcript_source()) live = true;
            if (!live || p.state != PaneState::Confirmed) return;
        }
    }
    if ((op->dirty && !op->checkpoint()) || !op->erase()) {
        launch_error(msg("Restored terminals are running, but recovery could not be finalized. Retry from the restore review."));
        return;
    }
    if (op->group) op->group->incomplete = false;
    else workspace_.partial_restore = false;
    workspace_.restore.reset();
}

void TerminalTabs::restore_ended(const TerminalWidget *view) {
    auto op = restore_operation_.lock();
    auto dir = shell_dirs_.find(view);
    if (!op || workspace_.restore != op || dir == shell_dirs_.end()) return;
    auto *p = op->log.find(restore_window_, dir->second.id);
    if (!p || p->state != PaneState::Confirmed) return;
    p->state = PaneState::Ended;
    p->detail = view->closing() || closing_window_ ? "Closed" : "Shell exited";
    if (!op->checkpoint()) std::fprintf(stderr, "szponterm: could not checkpoint ended pane\n");
}

void TerminalTabs::retry_tab(Tab tab) {
    if (closing_window_ || dialog_->is_visible() || write_ || pending_ || !restore_dirs_.empty() || !reopening_.empty()) return;
    auto it = shell_dirs_.find(tab.get());
    if (it == shell_dirs_.end() || !it->second.failed) return;
    dialog_->present(msg("Could not start tab"), diagnostic(retry_options_.at(tab.get()).error) + "\n" + it->second.path,
        msg("Retry"), [this, tab] { launch_saved(tab); },
        msg("Change folder"), [this, tab] { choose_directory(tab); });
}

void TerminalTabs::choose_directory(Tab retry) {
    if (closing_window_ || dialog_->is_visible() || write_ || pending_ || !restore_dirs_.empty() || !reopening_.empty()) return;
    cancel_drag();
    hide_sessions();
    if (auto *focus = window_.focused_widget()) previous_focus_ = focus->weak_from_this();
    std::string initial = retry ? shell_dirs_.at(retry.get()).path : current()->working_directory();
    set_input_hint(msg("Working directory"));
    name_input_->set_text(initial.empty() ? home_directory() : initial);
    name_input_->set_visible(true);
    submit_input_ = [this, retry](std::string path) {
        if (path.empty()) return session_notice(msg("Enter a working directory."));
        if (!retry) return open_directories({path});
        auto it = shell_dirs_.find(retry.get());
        if (it == shell_dirs_.end() || !it->second.failed) return;
        // Only an explicit new selection can approve a different generation.
        it->second.path = std::move(path);
        it->second.identity = {};
        launch_saved(retry);
    };
    dialog_->present(retry ? msg("Change working directory") : msg("New tab in folder"), "", msg("Start"),
        [this, submit = submit_input_] { submit(name_input_->text()); });
    name_input_->set_focus();
}

void TerminalTabs::launch_saved(Tab tab, std::string error) {
    auto it = shell_dirs_.find(tab.get());
    if (it == shell_dirs_.end() || !it->second.failed || pending_ || closing_window_) return;
    auto &saved = it->second;
    if (error.empty()) error = prepare_directory(saved);
    auto op = restore_operation_.lock();
    auto *pane = op && workspace_.restore == op ? op->log.find(restore_window_, saved.id) : nullptr;
    bool rejected = !error.empty();
    if (pane && !rejected) {
        if (restore_dirs_.empty() && !op->matches_disk())
            return launch_error(msg("Saved layout changed. Review the interrupted restore before retrying."));
        pane->state = PaneState::Starting;
        pane->folder = saved.path;
        pane->identity = saved.identity;
        pane->detail.clear();
        if (!op->checkpoint()) error = "Cannot sync restore journal";
    }
    pending_ = tab;
    auto complete = [weak = weak_from_this(), error, rejected, op](bool ok) {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self || !self->pending_) return;
        auto view = std::move(self->pending_);
        auto &dir = self->shell_dirs_.at(view.get());
        auto *pane = op && self->workspace_.restore == op ? op->log.find(self->restore_window_, dir.id) : nullptr;
        if (pane) {
            pane->state = ok ? PaneState::Confirmed : rejected ? PaneState::Rejected : PaneState::Failed;
            pane->detail = ok ? std::string{} : error.empty() ? view->start_error() : error;
            if (!valid_name(pane->detail)) pane->detail = "PTY startup failed";
            if (!op->checkpoint()) std::fprintf(stderr, "szponterm: cannot sync restore progress\n");
        }
        if (ok) {
            dir.failed = false;
            if (self->workspace_.isolated || self->retry_options_.at(view.get()).command.empty()) self->remember_directory(view);
            else self->shell_dirs_.erase(view.get());
            self->retry_options_.erase(view.get());
        } else {
            // A named snapshot checks retry slots at save time. A successful
            // retry repairs that slot; discarding it marks the group incomplete.
            auto &options = self->retry_options_.at(view.get());
            if (options.restored && !self->set_) self->workspace_.partial_restore = true;
            if (!self->restore_dirs_.empty()) ++self->failed_spawns_;
            options.error = error.empty() ? view->start_error() : error;
            std::fprintf(stderr, "szponterm: %s: %s\n", options.error.c_str(), dir.path.c_str());
            view->set_start_notice(tr("Ctrl+Shift+R: Retry  ·  ") + reason_text(options.error) + ": " + dir.path);
        }
        self->sync_window_title();
        if (pane && self->restore_dirs_.empty()) self->settle_restore();
        // Even a synchronous failure must unwind before the next slot.
        Application::instance()->set_timeout(0, [weak] {
            auto owner = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
            if (!owner) return;
            if (!owner->restore_dirs_.empty()) owner->restore_next();
            else if (owner->close_after_spawn_ && !owner->pending_) {
                owner->close_after_spawn_ = false;
                owner->close_window();
            }
        });
    };
    if (!error.empty()) return complete(false);
    tab->set_start_notice(tr("Starting terminal…"));
    const auto &options = retry_options_.at(tab.get());
    TerminalProfiles::instance().refresh();
    saved.launch_shell = TerminalProfiles::instance().current().shell;
    tab->start_async(options.command, options.title, saved.path, complete, saved.identity);
}

void TerminalTabs::clear_session() {
    if (workspace_.isolated || closing_window_ || dialog_->is_visible() || session_busy()) return;
    hide_sessions();
    auto job = std::make_shared<SessionWrite>();
    job->task = SessionWrite::Task::InspectClear;
    run_session_job(job);
}

void TerminalTabs::manage_sets() {
    if (workspace_.isolated || closing_window_ || dialog_->is_visible() || tabs_.empty()) return;
    cancel_drag();
    hide_sessions();
    if (session_busy()) return session_notice(msg("Finish the pending session operation first."));
    auto job = std::make_shared<SessionWrite>();
    job->edit = SessionWrite::Edit::List;
    run_session_job(job);
}

void TerminalTabs::show_sets(Job job) {
    actions_.clear();
    menu_job_ = job;
    std::vector<ListEntry> entries;
    if (job->browsing_versions) {
        entries.push_back({tr("Back to session sets"), tr("Newest first · last 16 changes"), {}});
        size_t number = 0;
        for (auto it = job->catalog.history.rbegin(); it != job->catalog.history.rend(); ++it) {
            auto reason = it->reason == 'D' ? tr("Deleted") : it->reason == 'I' ? tr("Replaced by import") : tr("Updated");
            entries.push_back({std::to_string(++number) + ". " + it->name, reason, {}});
        }
    } else if (!job->key.empty()) {
        entries = {{tr("Use at startup"), job->key, {}}, {tr("Rename…"), job->key, {}}, {tr("Delete…"), job->key, {}},
                   {tr("Export set…"), job->key, {}}, {tr("Merge into this window…"), job->key, {}}};
    } else {
        entries.push_back({tr("Save these windows as…"), {}, {}});
        entries.push_back({tr("Last session"), job->catalog.startup.empty() ? tr("Startup") : tr("Automatic"), {}});
        entries.push_back({tr("Import set…"), tr("Preview and map folders"), {}});
        entries.push_back({tr("Set history…"), std::to_string(job->catalog.history.size()) + tr(" versions"), {}});
        for (auto &[name, payload] : job->catalog.sets) {
            std::string label = name == job->catalog.startup ? tr("Startup") : "";
            if (set_ && set_->name == name) label += tr(" • Open");
            entries.push_back({tr("Set: ") + name, label, {}});
        }
    }
    layout_tabs(false);
    sessions_->set_entries(std::move(entries));
    sessions_->set_selected(0);
    sessions_->set_visible(true);
    sessions_->set_focus();
}

void TerminalTabs::select_set(int index) {
    auto job = std::move(menu_job_);
    hide_sessions();
    if (index < 0 || index >= job->menu_rows() || session_busy()) return;
    if (job->browsing_versions) {
        if (!index) {
            job->browsing_versions = false;
            return show_sets(job);
        }
        job->revision = job->catalog.history.size() - index;
        job->key = job->catalog.history[job->revision].name;
        if (job->catalog.sets.count(job->key) && job->key.size() <= 59) job->key += " copy";
        job->edit = SessionWrite::Edit::Preview;
        return run_session_job(job);
    }
    auto startup = [this, job] {
        job->edit = SessionWrite::Edit::Startup;
        run_session_job(job);
    };
    if (!job->key.empty()) {
        if (!index) return startup();
        if (index == 1) return prompt_set(job, true);
        if (index == 3) return prompt_transfer(job, true);
        if (index == 4) return restore_session({}, job->key, false, job->encoded);
        dialog_->present(msg("Delete ") + job->key + "?",
            job->catalog.startup == job->key ? msg("Startup will revert to Last session.") : msg("Open tabs stay live. The layout moves to set history."),
            msg("Delete"), [this, job] {
                job->edit = SessionWrite::Edit::Delete;
                run_session_job(job);
            });
        return;
    }
    if (!index) return prompt_set(job, false);
    if (index == 1) {
        dialog_->present(msg("Last session"), msg("Automatically saved on closing the last window."),
            msg("Open Copy"), [this] { restore_session(); }, msg("Set Startup"), startup);
        return;
    }
    if (index == 2) return prompt_transfer(job, false);
    if (index == 3) {
        job->browsing_versions = true;
        return show_sets(job);
    }
    auto it = job->catalog.sets.begin();
    std::advance(it, index - 4);
    job->key = it->first;
    job->encoded = it->second;
    if (!decode_layout(job->encoded, job->layouts)) return session_notice(msg("Cannot read the saved layout."));
    size_t count = 0;
    for (auto &layout : job->layouts) count += layout.dirs.size();
    dialog_->present(job->key, std::to_string(job->layouts.size()) + msg(" new windows, ") + std::to_string(count) +
        msg(" panes.\nChoose Manage to merge selected panes."), msg("Open"), [this, job] {
            // Recovery may have completed a rename or deletion during review.
            // Recheck the reviewed bytes before creating any windows or PTYs.
            job->edit = SessionWrite::Edit::Automatic;
            job->task = SessionWrite::Task::Restore;
            job->layouts.clear();
            recover_restore(job);
        }, msg("Manage"), [this, job] { show_sets(job); });
}

void TerminalTabs::prompt_transfer(Job job, bool exporting) {
    auto home = home_directory();
    set_input_hint(msg("Absolute file path"));
    name_input_->set_text(home + (home.back() == '/' ? "" : "/") + "tabs.szp");
    name_input_->set_visible(true);
    submit_input_ = [this, job, exporting](std::string path) {
        if (!clean_path(path) || path == "/") return session_notice(msg("Use an absolute file path without . or .. components."));
        job->transfer_path = std::move(path);
        job->edit = exporting ? SessionWrite::Edit::Export : SessionWrite::Edit::Preview;
        run_session_job(job);
    };
    dialog_->present(exporting ? msg("Export to a new private file") : msg("Import session set"), "",
        exporting ? msg("Export") : msg("Preview"), [this, submit = submit_input_] { submit(name_input_->text()); });
    name_input_->set_focus();
}

void TerminalTabs::edit_import(Job job, int index) {
    // Row zero edits the destination name. Each other row maps one slot,
    // even when several source tabs shared the same directory.
    auto *row = index ? &job->restore.repairs[repair_rows_[index - 3]] : nullptr;
    set_input_hint(row ? msg("Absolute destination folder") : msg("New set name"));
    name_input_->set_text(!row ? job->key : row->error.empty() ? row->target.path : "");
    name_input_->set_visible(true);
    auto back = [this, job, index] {
        if (job->restore.joining) return review_merge(job, false);
        review_directories(job, index);
    };
    submit_input_ = [this, job, row, back](std::string value) {
        std::string error;
        if (!row) {
            if (!valid_set(value)) error = "Use 1–64 UTF-8 bytes without outer spaces or controls.";
            else job->key = value;
        } else {
            SessionDirectory target{value};
            if (!clean_path(value)) error = "Use an absolute folder without . or .. components.";
            else error = prepare_directory(target);
            if (error.empty() && !clean_path(target.path)) error = "Invalid resolved folder name.";
            if (error.empty()) {
                row->target = std::move(target);
                row->error.clear();
                row->reason = "Mapped";
                row->selected = true;
            }
        }
        if (!error.empty()) return dialog_->present(msg("Cannot apply change"), diagnostic(error), msg("Review"), back);
        back();
    };
    bool can_skip = row && row->error.empty() && !job->browsing_versions;
    dialog_->present(row ? msg("Assign destination folder") : job->browsing_versions ? msg("Restore under a new name") : msg("Import under a new name"), "", row ? msg("Map") : msg("Rename"),
        [this, submit = submit_input_] { submit(name_input_->text()); },
        !can_skip ? msg("Back") : row->selected ? msg("Skip tab") : msg("Select tab"),
        [row, back, can_skip] {
            if (can_skip) row->selected = !row->selected;
            back();
        });
    name_input_->set_focus();
}

void TerminalTabs::import_set(Job job) {
    const auto &rows = job->restore.repairs;
    if (job->browsing_versions) {
        if (job->catalog.sets.count(job->key)) return edit_import(job, 0);
        if (std::any_of(rows.begin(), rows.end(), [](const auto &row) { return !row.selected; }))
            return dialog_->present(msg("Unavailable directories"), msg("Assign a verified folder to every pane before saving."),
                msg("Review"), [this, job] { review_directories(job); });
        auto save = [this, job](bool startup) {
            job->startup = startup;
            job->edit = SessionWrite::Edit::Recover;
            run_session_job(job);
        };
        return dialog_->present(msg("Restore as ") + job->key + "?", msg("Save a copy without opening terminals.\nUse this set at the next startup?"),
            msg("Save only"), [save] { save(false); }, msg("Set startup"), [save] { save(true); });
    }
    if (std::none_of(rows.begin(), rows.end(), [](const auto &row) { return row.selected; }))
        return dialog_->present(msg("No tabs selected"), msg("Select or map at least one tab."),
            msg("Review"), [this, job] { review_directories(job); });
    auto publish = [this, job] {
        job->edit = SessionWrite::Edit::Import;
        run_session_job(job);
    };
    if (!job->catalog.sets.count(job->key)) return publish();
    dialog_->present(msg("Replace saved set?"), job->key + msg("\nCancel skips this import."), msg("Replace"), publish,
                     msg("New name"), [this, job] { edit_import(job, 0); });
}

void TerminalTabs::prompt_set(Job job, bool rename) {
    submit_input_ = [this, job, rename](std::string name) {
        if (!valid_set(name)) return session_notice(msg("Use 1–64 UTF-8 bytes without outer spaces or controls."));
        if (rename) {
            if (job->catalog.sets.count(name)) return session_notice(msg("That set name already exists."));
            job->destination = name;
            job->edit = SessionWrite::Edit::Rename;
            return run_session_job(job);
        }
        job->key = name;
        job->edit = SessionWrite::Edit::Save;
        if (!job->catalog.sets.count(name)) return save_set(job);
        bool related = set_ && set_->name == name && !set_->saved.empty();
        if (related && (set_->merged || set_->saved != job->catalog.payload(name))) {
            dialog_->present(msg("Saved set changed"), msg("Merge changes or replace all disk-only tabs?"),
                msg("Merge"), [this, job] {
                    job->needs_merge = true;
                    job->baseline = set_->baseline;
                    save_set(job);
                }, msg("Replace"), [this, job] { save_set(job); });
        } else dialog_->present(msg("Replace ") + name + "?", msg("This replaces the saved windows and tabs."),
                                msg("Replace"), [this, job] { save_set(job); });
    };
    set_input_hint(msg("Session set name"));
    name_input_->set_text(rename ? job->key : set_ ? set_->name : "");
    name_input_->set_visible(true);
    dialog_->present(rename ? msg("Rename session set") : msg("Save windows as a session set"), "", msg("Save"),
        [this, submit = submit_input_] { submit(name_input_->text()); });
    name_input_->set_focus();
}

void TerminalTabs::save_set(Job job) {
    if (session_busy()) return session_notice(msg("Finish the pending session operation first."));
    bool incomplete = false;
    size_t total = 0;
    for (auto &[owner, window] : workspace_.windows) {
        if (owner->closing_window_ || owner->set_ != set_) continue;
        auto layout = owner->snapshot(incomplete);
        if (layout.dirs.empty()) continue;
        total += layout.dirs.size();
        job->layouts.push_back(std::move(layout));
    }
    if (!total || total > max_tabs) return session_notice(msg("A set requires 1–128 shell tabs."));
    std::sort(job->layouts.begin(), job->layouts.end(), [](const auto &a, const auto &b) {
        return a.order < b.order;
    });
    if (incomplete || partial_restore()) {
        if (job->catalog.sets.count(job->key))
            return session_notice(msg("Incomplete restore. Save working tabs under a new name."));
        dialog_->present(msg("Incomplete restore"), msg("Save only the working tabs in a new set?"), msg("Save"),
                         [this, job] { run_session_job(job); });
    } else run_session_job(job);
}

void TerminalTabs::set_result(Job job) {
    using Edit = SessionWrite::Edit;
    if (job->edit == Edit::Export || job->edit == Edit::Preview) {
        if (stay_open_) return;
        if (job->edit == Edit::Preview) {
            if (job->result != Publication::Saved) return session_notice(job->browsing_versions ? msg("Cannot read this version.") : msg("Cannot read a valid portable session set."));
            return review_directories(job);
        }
        if (job->result == Publication::Unsynced) return session_notice(msg("Export created, but directory sync failed."));
        if (job->result != Publication::Saved) return session_notice(msg("Cannot export. Check HOME, permissions and use a new filename."));
        return session_notice(msg("Exported private file: ") + job->transfer_path);
    }
    if (job->edit == Edit::List) {
        if (stay_open_) return;
        if (job->result != Publication::Saved) return session_notice(msg("Cannot read session sets."));
        return show_sets(job);
    }
    if (job->result == Publication::Saved || job->result == Publication::Unsynced) {
        if (job->edit == Edit::Save && set_) {
            set_->name = job->key;
            set_->saved = job->encoded;
            set_->baseline = job->layouts;
            set_->merged = job->merged;
            for (auto &layout : job->candidate) {
                set_->used_ids.insert(layout.id);
                for (auto &dir : layout.dirs) set_->used_ids.insert(dir.id);
            }
        } else if (job->edit == Edit::Rename || job->edit == Edit::Delete) {
            for (auto &[owner, window] : workspace_.windows) {
                auto group = owner->set_;
                if (group && group->name == job->key) group->name = job->destination;
            }
        }
    }
    if (stay_open_) return;
    auto retry = [this, job] { run_session_job(job); };
    switch (job->result) {
    case Publication::Saved:
        if (job->edit == Edit::Recover) return session_notice(msg("Restored set: ") + job->key);
        if (job->edit == Edit::Import) return session_notice(msg("Imported set: ") + job->key);
        return session_notice(job->edit == Edit::Save ? msg("Saved set: ") + job->key : msg("Session sets updated."));
    case Publication::Conflict:
        if (job->conflict.decision) {
            dialog_->present(job->conflict.title(), job->conflict.detail(),
                msg("Use Local"), [job, retry] { job->choices.push_back(false); retry(); },
                msg("Use Disk"), [job, retry] { job->choices.push_back(true); retry(); });
        } else dialog_->present(msg("Session set conflict"), job->conflict.title(), msg("Reload"), [this] { manage_sets(); });
        break;
    case Publication::Unknown:
        dialog_->present(msg("Save outcome unknown"), msg("Check the published version before retrying."), msg("Check"), retry);
        break;
    case Publication::Unsynced:
        job->task = SessionWrite::Task::Sync;
        dialog_->present(msg("Directory sync failed"), msg("Published changes may not survive a crash."), msg("Retry sync"), retry);
        break;
    case Publication::Failed:
        if (job->edit == Edit::Import || job->edit == Edit::Recover) {
            dialog_->present(job->browsing_versions ? msg("Restore failed") : msg("Import failed"), msg("Check folders, permissions and free space."), msg("Review"), [this, job] {
                job->edit = Edit::Preview;
                review_directories(job);
            });
            break;
        }
        dialog_->present(msg("Cannot update session sets"), msg("Check directories, permissions and free space."), msg("Retry"), retry);
        break;
    }
}

void TerminalTabs::remember_directory(const Tab &tab) {
    auto it = shell_dirs_.find(tab.get());
    if (it == shell_dirs_.end() || it->second.failed || tab->closing() || tab->finished()) return;
    auto dir = tab->working_directory();
    if (dir.empty() || dir == it->second.path) return;
    // Pin the first observed generation, even if this name is later reused
    // while the shell is idle or after its /proc entry disappears.
    it->second.path = std::move(dir);
    it->second.identity = {};
    check_directory(it->second);
}

WindowLayout TerminalTabs::snapshot(bool &incomplete) {
    sync_pane_focus();
    std::vector<SessionDirectory> dirs;
    size_t active = 0;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        size_t first = dirs.size();
        for (const auto &[view, slot] : tabs_[i].panes) {
            auto shell = shell_dirs_.find(view.get());
            if (view->closing() || shell == shell_dirs_.end()) continue;
            if (shell->second.failed) {
                incomplete = true;
                continue;
            }
            remember_directory(view);
            dirs.push_back(shell->second);
            dirs.back().slot = slot;
            if (dirs.back().path.empty()) dirs.back().path = home_directory();
            auto name = names_.find(view.get());
            dirs.back().name = name == names_.end() ? std::string{} : name->second;
        }
        std::vector<PaneSlot *> kept;
        for (size_t j = first; j < dirs.size(); ++j) kept.push_back(&dirs[j].slot);
        prune_slots(kept);
        for (size_t j = first; j < dirs.size(); ++j)
            if (dirs[j].slot.focused && (int(i) <= active_tab_ || first == 0)) active = j;
    }
    return {std::move(dirs), active, window_id_, window_order_};
}

bool TerminalTabs::begin_session_commit(Review approved, uint64_t close_generation) {
    if (set_ || workspace_.isolated || !workspace_.save_on_close) return false;
    if (workspace_.partial_restore) return false;
    auto layout = snapshot(workspace_.partial_restore);
    auto &dirs = layout.dirs;
    auto active = layout.active;
    if (dirs.empty() && workspace_.closed.empty()) return false;
    // Keep a contiguous range containing the selection even for oversized windows.
    if (dirs.size() > max_tabs) {
        workspace_.partial_restore = true;
        size_t first = active >= max_tabs ? active + 1 - max_tabs : 0;
        dirs.erase(dirs.begin(), dirs.begin() + first);
        dirs.resize(max_tabs);
        active -= first;
        for (size_t start = 0; start < dirs.size();) {
            std::vector<PaneSlot *> slots;
            do { slots.push_back(&dirs[start++].slot); }
            while (start < dirs.size() && !dirs[start].slot.first());
            prune_slots(slots);
        }
    }
    // Consecutive WM_DELETE_WINDOW requests (including logout) form a single
    // layout. Only the last live window publishes, even while others drain.
    size_t total = dirs.size();
    for (auto &layout : workspace_.closed) total += layout.dirs.size();
    while (total > max_tabs) {
        total -= workspace_.closed.front().dirs.size();
        workspace_.closed.erase(workspace_.closed.begin());
        workspace_.partial_restore = true;
    }
    for (const auto &entry : workspace_.windows) {
        auto *other = entry.first;
        if (other != this && !other->set_ && !other->closing_window_ &&
            (other->pending_ || !other->restore_dirs_.empty() || !other->reopening_.empty() ||
             std::any_of(other->tabs_.begin(), other->tabs_.end(), [](const auto &tab) {
                 return std::any_of(tab.panes.begin(), tab.panes.end(), [](const auto &p) { return !p.view->closing(); });
             }))) {
            if (!dirs.empty()) workspace_.closed.push_back({std::move(dirs), active, window_id_, window_order_});
            return false;
        }
    }
    auto job = std::make_shared<SessionWrite>();
    job->version = workspace_.version;
    job->directory = workspace_.directory;
    job->baseline = workspace_.baseline;
    job->needs_merge = workspace_.needs_merge;
    job->unreadable = workspace_.unreadable;
    job->layouts = workspace_.closed;
    if (!dirs.empty()) job->layouts.push_back({std::move(dirs), active, window_id_, window_order_});
    std::sort(job->layouts.begin(), job->layouts.end(), [](const auto &a, const auto &b) {
        return a.order < b.order;
    });
    job->approved = std::move(approved);
    job->close_generation = close_generation;
    if (workspace_.partial_restore) {
        dialog_->present(msg("Incomplete session restore"), msg("The saved layout will be kept. Cancel returns to the terminal."),
            msg("Keep Disk"), [this, job] { request_close(nullptr, job->approved, true, job->close_generation); });
    } else run_session_job(job);
    return true;
}

struct TerminalTabs::ProjectImport {
    enum class Placement { Tabs, Columns, Rows } placement{};
    std::weak_ptr<TerminalWidget> pair;
    std::string title, prefix;
    SessionDirectory base;
    std::vector<std::string> originals;

    struct Row {
        X11Backend::FileSource source;
        file_version_t parent{};
        SessionDirectory directory{};
        std::string error{};
        bool selected{}, duplicate{}, opened{}, failed{};

        std::string inspect(const ProjectImport &project) {
            using SzpontDesktop::DocumentLaunch::same_object;
            auto &path = source.path;
            const bool folders = !project.list.empty();
            if (path.empty() && !error.empty()) return error;
            if (path.size() > max_directory) return "Path too long";
            if (!clean_path(path, folders)) return "Invalid absolute path";
            file_version_t named{};
            if (szpont_lversion(path.c_str(), &named) || !named.filesystem || !named.generation)
                return "Source unavailable";
            if (source.version.filesystem && !same_object(source.version, named)) return "Source replaced";
            source.version = named;
            if (parent.filesystem) {
                SessionDirectory base{path.substr(0, std::max<size_t>(1, path.rfind('/'))), parent};
                if (check_directory(base) != Location::Ready) return "Source folder changed";
            }
            char resolved[PATH_MAX];
            struct stat st{};
            if (!realpath(path.c_str(), resolved) || stat(resolved, &st)) return "Source unavailable";
            std::string target = resolved;
            if (S_ISREG(st.st_mode) && folders) return "File · use nano import";
            if (S_ISREG(st.st_mode)) target.resize(std::max<size_t>(1, target.rfind('/')));
            else if (!S_ISDIR(st.st_mode)) return "Not a folder or document";
            if (!clean_path(target, folders)) return "Invalid or long folder path";
            if (!project.base.path.empty() && !under_prefix(target, project.base.path)) return "Outside new base";
            if (!directory.path.empty() && directory.path != target) return "Target changed";
            SessionDirectory candidate{target, directory.identity};
            auto problem = prepare_directory(candidate);
            if (!problem.empty()) return problem;
            if (access(candidate.path.c_str(), R_OK | X_OK)) return "Folder inaccessible";
            file_version_t after{};
            if (szpont_lversion(path.c_str(), &after) || !same_object(named, after)) return "Source changed";
            directory = std::move(candidate);
            return {};
        }
    };
    std::vector<Row> rows;
    std::string list;
    file_version_t version{};
    size_t cursor{}, duplicates{}, opened{};
    bool cut{}, report{};

    size_t controls() const { return list.empty() || opened ? 5 : base.path.empty() ? 6 : 7; }

    std::string remap(std::string old, std::string replacement) {
        while (old.size() > 1 && old.back() == '/') old.pop_back();
        SessionDirectory root{replacement};
        if (!old.empty() && (!clean_path(old, true) || replacement.empty())) return "Invalid old folder prefix.";
        if (!replacement.empty()) {
            auto issue = prepare_directory(root);
            if (!issue.empty()) return "New base: " + issue;
            if (!clean_path(root.path, true)) return "Invalid new base.";
        }
        FileSelection selection;
        for (const auto &name : originals) {
            std::string path = name;
            if (!root.path.empty()) {
                if (old.empty() ? name.front() == '/' : !under_prefix(name, old)) path.clear();
                else {
                    auto suffix = name.substr(old.size());
                    if (!suffix.empty() && suffix.front() == '/' && old != "/") suffix.erase(0, 1);
                    path = root.path;
                    if (!suffix.empty()) path += (path == "/" ? "" : "/") + suffix;
                }
            }
            selection.files.push_back({std::move(path), {}});
        }
        prefix = std::move(old);
        base = std::move(root);
        rows.clear();
        report = false;
        prepare(std::move(selection));
        return {};
    }

    std::string validate(Row &row) {
        if (!base.path.empty() && check_directory(base) != Location::Ready) return "Base folder changed";
        return row.inspect(*this);
    }

    bool unchanged() const {
        file_version_t token{};
        return list.empty() || (DocumentSetImport::inspect(list, token) && same_version(token, version));
    }

    void prepare(FileSelection selection) {
        cut = selection.cut;
        duplicates = selection.duplicates;
        ProjectFolders unique;
        for (auto &file : selection.files) {
            Row row{std::move(file)};
            if (!selection.parents.empty()) row.parent = selection.parents[rows.size()];
            row.error = row.source.path.empty() && !list.empty() ? "Outside source base" : row.inspect(*this);
            row.failed = !row.error.empty();
            if (row.error.empty()) {
                row.duplicate = !unique.add(row.directory);
                row.selected = !row.duplicate;
                duplicates += row.duplicate;
            }
            rows.push_back(std::move(row));
        }
    }
};

void TerminalTabs::choose_project(bool clipboard) {
    if (closing_window_ || tabs_.empty() || dialog_->is_visible() || session_busy()) return;
    hide_sessions();
    auto &backend = X11Backend::instance();
    auto request = ++project_request_; // Cancelling a paste invokes its callback synchronously.
    backend.cancel_pastes(this);
    if (clipboard) {
        backend.paste_data(window_.backend_handle(),
            {FileSelection::search_cut, FileSelection::native, FileSelection::gnome, FileSelection::uris},
            [weak = weak_from_this(), request](std::optional<X11Backend::SelectionData> data) {
                auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
                if (!self || request != self->project_request_ || self->closing_window_ ||
                    self->dialog_->is_visible() || self->session_busy()) return;
                if (!data || !X11Backend::instance().selection_current(data->owner))
                    return self->session_notice(msg("Clipboard file selection unavailable or changed."));
                FileSelection selection;
                if (auto issue = FileSelection::decode(*data, DocumentSetImport::record_limit, selection))
                    return self->session_notice(*issue == FileSelection::Error::TooMany ?
                        msg("Selection exceeds 1024 locations.") : msg("Invalid local file selection."));
                auto project = std::make_shared<ProjectImport>();
                project->prepare(std::move(selection));
                self->review_project(std::move(project));
            }, this);
        return;
    }
    auto cwd = current()->working_directory();
    project_picker_ = terminal_picker("Open project folders", false,
        cwd.empty() ? home_directory() : cwd, &window_, std::vector<FilePicker::Filter>{{"NUL paths", {"files0"}}});
    project_picker_->set_multiple(true);
    project_picker_->on_paths.connect([weak = weak_from_this()](const auto &files) {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self || self->closing_window_ || self->dialog_->is_visible() || self->session_busy()) return;
        if (files.size() != 1) return self->session_notice(msg("Select one project collection."));
        self->open_project(files.front().path, {}, {}, {}, files.front().version);
    });
    project_picker_->show();
}

void TerminalTabs::open_project(const std::string &path, std::string prefix, std::string base,
                                const std::string &title, file_version_t expected) {
    if (closing_window_ || dialog_->is_visible() || session_busy()) return;
    auto project = std::make_shared<ProjectImport>();
    project->list = path;
    project->title = title;
    std::string bytes;
    if (!read_snapshot(path, project->version, bytes, DocumentSetImport::byte_limit, false) ||
        (expected.filesystem && !same_version(expected, project->version)))
        return session_notice(msg("Collection unreadable, changed or larger than 512 KiB."));
    if (bytes.empty() || bytes.back() != '\0') return session_notice(msg("Empty or incomplete files0 collection."));
    for (size_t pos = 0; pos < bytes.size();) {
        if (project->originals.size() == DocumentSetImport::record_limit)
            return session_notice(msg("Collection exceeds 1024 locations."));
        auto end = bytes.find('\0', pos);
        if (end == pos || end - pos >= PATH_MAX)
            return session_notice(msg("Empty or oversized folder record #") + std::to_string(project->originals.size() + 1));
        project->originals.emplace_back(bytes, pos, end - pos);
        pos = end + 1;
    }
    auto error = project->remap(std::move(prefix), std::move(base));
    if (!error.empty()) return session_notice(diagnostic(error));
    review_project(std::move(project));
}

void TerminalTabs::map_project(std::shared_ptr<ProjectImport> project, std::optional<std::string> prefix) {
    set_input_hint(prefix ? msg("New absolute directory") : msg("Old absolute prefix (blank for relative records)"));
    name_input_->set_text(prefix ? project->base.path : project->prefix);
    name_input_->set_visible(true);
    submit_input_ = [this, project, prefix](const std::string &value) {
        if (!prefix) return map_project(project, value);
        auto issue = value.empty() || value.front() != '/' ? "Enter an absolute destination." : project->remap(*prefix, value);
        if (issue.empty()) return review_project(project);
        dialog_->present(msg("Cannot map folders"), diagnostic(issue), msg("Edit"), [this, project, prefix] { map_project(project, prefix); },
                         msg("Back"), [this, project] { review_project(project); });
    };
    dialog_->present(prefix ? msg("New project base") : msg("Old project base"), "", prefix ? msg("Preview") : msg("Next"),
        [this, submit = submit_input_] { submit(name_input_->text()); }, msg("Back"), [this, project] { review_project(project); });
    name_input_->set_focus();
}

void TerminalTabs::review_project(std::shared_ptr<ProjectImport> project, int index) {
    if (!dialog_->is_visible()) {
        cancel_drag();
        hide_sessions();
        project_review_ = project;
        dialog_->present(msg("Project folders"), "", msg("Cancel"), {});
    }
    size_t selected = 0, failed = 0;
    std::vector<ListEntry> entries(project->controls());
    size_t n = 0;
    for (const auto &row : project->rows) {
        selected += row.selected;
        failed += row.failed;
        auto label = std::to_string(++n) + (row.selected ? " [x] " : " [ ] ");
        const auto &original = project->list.empty() ? row.source.path : project->originals[n - 1];
        const auto &target = row.directory.path.empty() ? row.source.path : row.directory.path;
        label += folder_label(target.empty() ? original : target);
        if (!target.empty() && target != original) label += " ← " + folder_label(original);
        std::string status = row.opened ? tr("Opened") : row.duplicate ? tr("Duplicate") :
                             row.error.empty() ? tr("Ready") : reason_text(row.error);
        entries.push_back({std::move(label), std::move(status), {}});
    }
    auto capacity = document_capacity();
    using Placement = ProjectImport::Placement;
    const char *mode = project->placement == Placement::Tabs ? tr("New tabs") :
                       project->placement == Placement::Columns ? tr("Paired columns") : tr("Paired rows");
    entries[0] = {(project->report ? tr("Retry ") : tr("Open ")) + std::to_string(selected) + " · " + mode,
                  (selected > capacity ? tr("Tab limit · ") : "") + std::to_string(capacity) + tr(" free"), {}};
    entries[1] = {tr("Clear selection"), std::to_string(project->opened) + tr(" opened · ") + std::to_string(failed) + tr(" failed"), {}};
    entries[2] = {project->report ? tr("Select failed up to limit") : tr("Select up to limit"),
                  std::to_string(project->duplicates) + tr(" duplicates"), {}};
    entries[3] = {tr("Cancel"), project->cut ? tr("Cut · no files will move") : tr("Toggle a row to recheck"), {}};
    entries[4] = {tr("Placement: ") + std::string(mode), tr("Cycle tabs / columns / rows"), {}};
    if (project->controls() >= 6)
        entries[5] = {tr("Map project base…"), project->base.path.empty() ? tr("Preview moved folders") : folder_label(project->base.path), {}};
    if (project->controls() == 7) entries[6] = {tr("Reset mapping"), tr("Use original paths"), {}};
    repairs_->arrange({0, 0, width(), height()});
    repairs_->set_entries(std::move(entries), index != 0);
    repairs_->set_selected(index);
    repairs_->set_visible(true);
    repairs_->set_focus();
}

void TerminalTabs::select_project(int index) {
    auto project = project_review_;
    int first = int(project->controls());
    if (index < 0 || size_t(index) >= project->rows.size() + first) return;
    if (index == 3) return dialog_->dismiss();
    if (index == 4) {
        using Placement = ProjectImport::Placement;
        project->placement = project->placement == Placement::Tabs ? Placement::Columns :
                             project->placement == Placement::Columns ? Placement::Rows : Placement::Tabs;
        return review_project(project, index);
    }
    if (index == 5 && index < first) {
        dialog_->dismiss();
        return map_project(project);
    }
    if (index == 6 && index < first) {
        project->remap({}, {});
        return review_project(project);
    }
    auto capacity = document_capacity();
    if (!index) {
        size_t count = std::count_if(project->rows.begin(), project->rows.end(), [](auto &r) { return r.selected; });
        if (!count || count > capacity || session_busy()) return review_project(project);
        if (!project->unchanged()) {
            dialog_->dismiss();
            return session_notice(msg("Collection changed. Open it again to review the current folders."));
        }
        bool changed = false;
        for (auto &row : project->rows) if (row.selected) {
            row.error = project->validate(row);
            if (!row.error.empty()) {
                row.selected = false;
                row.failed = changed = true;
            }
        }
        if (changed) return review_project(project);
        dialog_->dismiss();
        project->cursor = 0;
        project->pair.reset();
        project_launch_ = std::move(project);
        return next_project_folder();
    }
    for (auto &row : project->rows) {
        if (index >= first && &row != &project->rows[index - first]) continue;
        if (row.opened || row.duplicate) continue;
        if (index == 1 || (index >= first && row.selected)) { row.selected = false; continue; }
        if (index == 2 && (!capacity || (project->report && !row.failed))) { row.selected = false; continue; }
        if (!row.error.empty()) {
            row.error = project->validate(row);
            if (!row.error.empty()) continue;
            for (const auto &other : project->rows) {
                if (&other != &row && !other.duplicate &&
                    SzpontDesktop::DocumentLaunch::same_object(row.directory.identity, other.directory.identity)) {
                    row.duplicate = true;
                    row.failed = false;
                    ++project->duplicates;
                    break;
                }
            }
        }
        row.selected = !row.duplicate;
        if (index == 2 && row.selected) --capacity;
    }
    review_project(project, index);
}

void TerminalTabs::next_project_folder() {
    auto &batch = *project_launch_;
    while (!close_after_spawn_ && batch.cursor < batch.rows.size()) {
        auto &row = batch.rows[batch.cursor++];
        if (!row.selected) continue;
        row.selected = false;
        row.failed = true;
        if (!document_capacity()) row.error = "Tab limit reached";
        else if (!batch.unchanged()) row.error = "Collection changed";
        else row.error = batch.validate(row);
        if (row.error.empty()) return start_tab({}, batch.title, row.directory);
    }
    auto done = std::move(project_launch_);
    if (close_after_spawn_) {
        close_after_spawn_ = false;
        return close_window();
    }
    if (std::any_of(done->rows.begin(), done->rows.end(), [](auto &row) { return row.failed; })) {
        done->report = true;
        project_retry_ = done;
        if (!dialog_->is_visible()) review_project(done);
    } else if (project_retry_ == done) project_retry_.reset();
}

DocumentTarget TerminalTabs::document_target() {
    if (tabs_.empty()) return {};
    sync_pane_focus();
    const auto &group = tabs_[active_tab_];
    auto activity = group.selected->activity();
    if (activity.leader <= 1 || activity.foreground <= 1 || group.selected->closing()) return {};
    for (size_t i = 0; i < group.panes.size(); ++i) {
        if (group.panes[i].view != group.selected) continue;
        return {group.panes.front().view, group.selected, active_tab_, i, activity.leader, activity.foreground};
    }
    return {};
}

void TerminalTabs::choose_documents(bool positions) {
    hide_sessions();
    if (session_busy()) return session_notice(msg("Finish the pending session operation first."));
    auto cwd = current()->working_directory();
    document_picker_ = terminal_picker(positions ? "Open positions0" : "Open files0",
        false, cwd.empty() ? home_directory() : cwd, &window_);
    document_picker_->set_multiple(true);
    document_picker_->on_paths.connect([weak = weak_from_this(), positions, target = document_target()](const auto &files) {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self || self->closing_window_ || self->dialog_->is_visible() || self->session_busy()) return;
        if (files.size() != 1) return self->session_notice(msg("Select one document list."));
        auto file = files.front();
        auto parent = file.path.substr(0, std::max<size_t>(1, file.path.rfind('/')));
        self->set_input_hint(msg("Blank for absolute paths or terminal directory"));
        self->name_input_->set_text(parent);
        self->name_input_->set_visible(true);
        self->submit_input_ = [owner = self.get(), file, positions, target](std::string base) {
            owner->load_documents(target, file.path, positions, base, {}, file.version);
        };
        self->dialog_->present(msg("Base folder for relative paths (blank for absolute)"), "", msg("Review"),
            [owner = self.get(), submit = self->submit_input_] { submit(owner->name_input_->text()); });
        self->name_input_->set_focus();
    });
    document_picker_->show();
}

size_t TerminalTabs::document_capacity() const {
    size_t used = 0;
    for (const auto &[owner, window] : workspace_.windows)
        if (!owner->closing_window_ && owner->set_ == set_)
            used += owner->all_panes().size() + bool(owner->pending_);
    return max_tabs - std::min(used, max_tabs);
}

void TerminalTabs::open_documents(const std::string &path, bool positions, const std::string &base,
                                  const std::string &title, file_version_t expected) {
    load_documents(document_target(), path, positions, base, title, expected);
}

bool Workspace::editing_in_nano(const file_version_t &version, const std::string &path) {
    nano_writers.erase(std::remove_if(nano_writers.begin(), nano_writers.end(), [](const NanoWriter &writer) {
        auto view = writer.view.lock();
        return !view || view->finished();
    }), nano_writers.end());
    return std::any_of(nano_writers.begin(), nano_writers.end(), [&](const NanoWriter &writer) {
        return writer.path == path || SzpontDesktop::DocumentLaunch::same_object(writer.version, version);
    });
}

static std::string document_list_error(const DocumentSetImport &draft);
static std::string document_error(const DocumentSetImport::Row &row);

static bool claim_documents(DocumentSetImport &draft) {
    auto file = std::make_shared<JournalFile>(ProfileKind::Documents);
    std::string bytes;
    if (!file->load(bytes, DocumentQueue::limit) || !same_version(file->revision, draft.queue_revision)) return false;
    draft.lease = std::move(file);
    return true;
}

static bool checkpoint_documents(DocumentSetImport &draft) {
    if (draft.journal_failed) return false;
    auto bytes = DocumentQueue::encode(draft);
    if (bytes.size() > DocumentQueue::limit || !draft.lease->store(std::move(bytes))) {
        draft.journal_failed = true;
        return false;
    }
    draft.queue_revision = draft.lease->revision;
    return true;
}

static bool remaining_documents(const DocumentSetImport &draft) {
    return std::any_of(draft.rows.begin(), draft.rows.end(), [](const auto &r) {
        return r.queued && r.result != DocumentSetImport::Result::Opened;
    });
}

// Preview and repair dialogs do not hold the account lock. Compare the
// revision again before committing a scan or accepting a replacement.
static bool save_document_review(DocumentSetImport &draft) {
    if (!claim_documents(draft)) return false;
    draft.journal_failed = false;
    DocumentSetImport check;
    bool saved = DocumentQueue::decode(DocumentQueue::encode(draft), check) && checkpoint_documents(draft);
    draft.lease.reset();
    return saved;
}

void TerminalTabs::recover_documents(bool startup) {
    if (closing_window_ || dialog_->is_visible() || session_busy()) return;
    workspace_.checked_documents = true;
    auto file = std::make_shared<JournalFile>(ProfileKind::Documents);
    std::string bytes;
    auto draft = std::make_shared<DocumentSetImport>();
    const bool loaded = file->load(bytes, DocumentQueue::limit);
    if (!loaded || (file->revision.filesystem && !DocumentQueue::decode(bytes, *draft))) {
        if (file->corrupt || loaded) {
            dialog_->present(msg("Document queue busy or unreadable."), msg("Discard document queue?"),
                msg("Discard"), [this, file] {
                    if (!file->erase()) session_notice(msg("Cannot sync document queue."));
                }, msg("Cancel"), {});
            return;
        }
        if (!startup || (errno != EWOULDBLOCK && errno != EAGAIN))
            session_notice(msg("Document queue busy or unreadable."));
        return;
    }
    if (!file->revision.filesystem || !remaining_documents(*draft)) {
        if (file->revision.filesystem && !file->erase()) return session_notice(msg("Cannot sync document queue."));
        if (!startup) session_notice(msg("No unfinished documents."));
        return;
    }
    draft->queue_revision = file->revision;
    scan_documents(std::move(draft));
}

void TerminalTabs::discard_documents(std::shared_ptr<DocumentSetImport> draft) {
    dialog_->dismiss();
    dialog_->present(msg("Discard document queue?"), msg("Open editors stay active. Pending launches will be forgotten."),
        msg("Discard"), [this, draft] {
            if (!claim_documents(*draft)) return session_notice(msg("Document queue busy or changed. Review it again."));
            auto file = std::move(draft->lease);
            if (!file->erase()) return session_notice(msg("Cannot sync document queue."));
            document_report_.reset();
        }, msg("Back"), [this, draft] { preview_ = draft; review_documents(); });
}

static void rescan_queue(DocumentSetImport &d) {
    using Result = DocumentSetImport::Result;
    // Never re-import a changed manifest. Rebind its guard only after marking
    // every remaining approval for explicit, individual review.
    auto issue = document_list_error(d);
    if (!issue.empty()) {
        SessionDirectory base{d.base_source};
        if (prepare_directory(base).empty()) d.base = base;
        file_version_t version{}, parent{};
        if (!szpont_lversion(d.list_directory.c_str(), &parent)) {
            if (DocumentSetImport::inspect(d.list, version)) {
                d.missing_list = false;
                d.list_parent = parent;
                d.version = version;
            } else if (szpont_lversion(d.list.c_str(), &version) && errno == ENOENT) {
                // A temporary manifest may be gone. Only the reviewed snapshot
                // can be used, and only while the name remains absent.
                d.list_parent = parent;
                d.missing_list = true;
            }
        }
    }
    auto approved = d.rows;
    for (auto &row : d.rows) {
        if (row.result == Result::Opened || row.result == Result::Conflict) continue;
        row.error.clear();
        auto error = issue.empty() ? document_error(row) : issue;
        if (!error.empty()) row.conflict(error);
        else if (d.rooted && !under_prefix(row.path, d.base.path)) row.conflict("Outside base directory");
    }
    d.analyze();
    for (size_t i = 0; i < d.rows.size() && !d.cancelled; ++i) {
        auto &row = d.rows[i];
        auto &old = approved[i];
        if (row.result == Result::Opened || row.result == Result::Conflict) continue;
        auto error = row.error.empty() ? document_error(row) : row.error;
        if (error.empty() && (!row.verified || row.encoding != old.encoding || row.bom != old.bom ||
                              row.nano_column != old.nano_column)) error = "Review required";
        if (!error.empty()) {
            row = std::move(old);
            row.conflict(error);
        } else {
            row.selected = false;
            if (row.result == Result::Failed) row.error = old.error.empty() ? "Launch failed" : old.error;
        }
    }
}

void TerminalTabs::load_documents(DocumentTarget target, const std::string &path, bool positions,
                                  const std::string &base, const std::string &title, file_version_t expected) {
    if (closing_window_ || dialog_->is_visible() || session_busy()) return;
    auto draft = std::make_shared<DocumentSetImport>();
    draft->target = std::move(target);
    char cwd[PATH_MAX];
    if (path.empty() || !getcwd(cwd, sizeof(cwd))) return launch_error(msg("Invalid path"));
    auto absolute = [&](const std::string &name) {
        return !name.empty() && name.front() == '/' ? name : std::string(cwd) + (strcmp(cwd, "/") ? "/" : "") + name;
    };
    draft->list = absolute(path);
    draft->list_directory = draft->list.substr(0, std::max<size_t>(1, draft->list.rfind('/')));
    draft->title = title;
    draft->base.path = base.empty() ? (tabs_.empty() ? "." : current()->working_directory()) : base;
    draft->base_source = absolute(draft->base.path);
    auto problem = prepare_directory(draft->base);
    if (!problem.empty()) return launch_error(msg("Base folder: ") + diagnostic(problem));
    if (szpont_lversion(draft->list_directory.c_str(), &draft->list_parent) ||
        !DocumentSetImport::inspect(path, draft->version) || (expected.filesystem && !same_version(expected, draft->version)))
        return launch_error(msg("Document list unreadable, changed or larger than 512 KiB."));
    draft->positioned = positions;
    draft->rooted = !base.empty();
    scan_documents(std::move(draft));
}

void TerminalTabs::scan_documents(std::shared_ptr<DocumentSetImport> draft) {
    if (pthread_create(&draft->worker, nullptr, [](void *arg) -> void * {
        auto &d = *static_cast<DocumentSetImport *>(arg);
        file_version_t version{};
        std::string bytes;
        if (d.recovering) {
            rescan_queue(d);
            d.done = true;
            return nullptr;
        }
        if (d.original) {
            if ((d.problem = document_list_error(d)).empty()) d.prepare_review();
        } else if (!read_snapshot(d.list, version, bytes, DocumentSetImport::byte_limit, false) || !same_version(version, d.version))
            d.problem = "Document list unreadable, changed or larger than 512 KiB.";
        else if ((d.problem = document_list_error(d)).empty()) d.problem = d.parse(bytes, d.positioned, d.rooted);
        if (d.problem.empty() && !d.cancelled) {
            d.analyze();
            for (auto &row : d.rows) {
                if (d.cancelled) break;
                if (row.error.empty()) {
                    if (auto error = document_error(row); !error.empty()) row.conflict(error);
                }
                if (!d.original && row.queued) {
                    if (!row.error.empty()) row.conflict(row.error);
                    else if (row.duplicate) row.queued = false;
                }
            }
            d.problem = document_list_error(d);
        }
        d.done = true;
        return nullptr;
    }, draft.get())) {
        if (!draft->original) return launch_error(msg("Cannot start document analysis"));
        draft->problem = "Cannot start document analysis";
        preview_ = draft;
        return review_documents();
    }
    scanning_ = draft;
    add_child(dialog_);
    dialog_->arrange({0, 0, width(), height()});
    dialog_->present(msg("Checking documents…"), draft->original ? msg("Cancel returns to the document list.") :
                     msg("Cancel returns to your tabs."), msg("Cancel"), {});
    scan_timer_ = Application::instance()->set_interval(25, [weak = weak_from_this()] {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self || !self->scanning_ || !self->scanning_->done) return;
        auto draft = std::move(self->scanning_);
        Application::instance()->cancel_timer(self->scan_timer_);
        self->scan_timer_ = 0;
        pthread_join(draft->worker, nullptr);
        if (self->closing_window_) return;
        if (draft->cancelled) {
            if (draft->original && !self->dialog_->is_visible()) {
                self->preview_ = draft->original;
                self->review_documents(draft->return_index);
            }
            return;
        }
        self->dialog_->dismiss();
        if (!draft->original && !draft->problem.empty()) return self->launch_error(diagnostic(draft->problem));
        if (!draft->original && !draft->recovering &&
            std::any_of(draft->rows.begin(), draft->rows.end(), [](const auto &row) {
                return row.queued && row.result == DocumentSetImport::Result::Conflict;
            })) {
            // Even an entirely missing set has no launch to trigger a checkpoint.
            draft->journal_failed = !save_document_review(*draft);
            if (!draft->journal_failed) self->workspace_.checked_documents = true;
        }
        self->preview_ = draft;
        self->review_documents();
    });
}

static std::string document_list_error(const DocumentSetImport &draft) {
    if (!draft.current_list()) return "Document list changed";
    auto base = draft.base;
    if (!draft.current_base() || check_directory(base) != Location::Ready) return "Base folder changed";
    return {};
}

static std::string document_error(const DocumentSetImport::Row &row) {
    file_version_t token{};
    char resolved[PATH_MAX];
    if (!realpath(row.source.c_str(), resolved)) return "Document inaccessible";
    if (row.path != resolved) return "Document replaced";
    if (szpont_lversion(row.directory.c_str(), &token)) return "Cannot verify parent folder";
    if (!SzpontDesktop::DocumentLaunch::same_object(row.parent, token)) return "Document replaced";
    if (!DocumentSetImport::inspect(row.path, token)) return "Document inaccessible";
    return row.version_error(token);
}

namespace {
using EditorGroup = DocumentSetImport::Hits;
enum class EditorReceipt { Failed, Sent, Unknown };

// Wait only for the detached receiver's exec receipt, never for the editor window.
EditorReceipt exec_editor(const DocumentSetImport &draft, const EditorGroup &group, char **argv, int input) {
    int receipt[2];
    if (pipe2(receipt, O_CLOEXEC)) return EditorReceipt::Failed;
    if (receipt[1] <= STDERR_FILENO) {
        int copy = fcntl(receipt[1], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        close(receipt[1]);
        if (copy < 0) { close(receipt[0]); return EditorReceipt::Failed; }
        receipt[1] = copy;
    }
    pid_t child = fork();
    if (!child) {
        close(receipt[0]);
        if (setsid() < 0) _exit(1);
        pid_t receiver = fork();
        if (receiver) _exit(receiver < 0 ? 1 : 0);
        auto fail = [&] {
            while (write(receipt[1], "!", 1) < 0 && errno == EINTR) {}
            _exit(127);
        };
        file_version_t version{};
        if (!draft.current_list() || !draft.current_base() || chdir(draft.base.path.c_str()) ||
            szpont_lversion(".", &version) ||
            !SzpontDesktop::DocumentLaunch::same_object(draft.base.identity, version)) fail();
        for (auto row : group) if (!document_error(*row).empty()) fail();
        int null = open("/dev/null", O_RDWR);
        if (null < 0) fail();
        for (int fd = STDERR_FILENO; fd >= 0; --fd) {
            int source = fd == STDIN_FILENO && input >= 0 ? input : null;
            if (source != fd && dup2(source, fd) < 0) fail();
        }
        if (null > STDERR_FILENO) close(null);
        execv(argv[0], argv);
        fail();
    }
    close(receipt[1]);
    int status{};
    pid_t waited = -1;
    if (child > 0) do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    char error;
    ssize_t n;
    do { n = read(receipt[0], &error, 1); } while (n < 0 && errno == EINTR);
    close(receipt[0]);
    if (child < 0 || n > 0 || (waited > 0 && WIFEXITED(status) && WEXITSTATUS(status)))
        return EditorReceipt::Failed;
    return waited > 0 && WIFEXITED(status) && n == 0 ? EditorReceipt::Sent : EditorReceipt::Unknown;
}

EditorReceipt dispatch_editor(const DocumentSetImport &draft, const EditorGroup &group) {
    namespace Launch = SzpontDesktop::DocumentLaunch;
    // Use xdg-open's sealed SZPOS1 transport for conversions as well: the
    // plain argv envelope carries identities but no code page.
    bool positions = draft.positioned || std::any_of(group.begin(), group.end(), [](auto row) {
        return row->bom || row->encoding != "UTF-8";
    });
    std::vector<std::string> args{"/usr/bin/szpontedit", positions ? "--positions0-from=-" : Launch::document_separator};
    std::vector<Launch::File> files;
    for (auto row : group) {
        files.push_back({row->path, row->version, row->parent, size_t(std::max(1L, row->line)),
                         size_t(std::max(1L, row->column)), row->encoding});
        if (!positions) args.push_back(row->path);
    }
    if (!positions && !Launch::attach(args, files)) return EditorReceipt::Failed;
    std::vector<char *> argv;
    for (auto &arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    int input = -1;
    if (positions && (input = SzpontDesktop::OpenPositionBatch::input(files)) < 0) return EditorReceipt::Failed;
    auto sent = exec_editor(draft, group, argv.data(), input);
    if (input >= 0) close(input);
    return sent;
}

} // namespace

void TerminalTabs::open_editor_batch(DocumentSetImport &draft) {
    using Result = DocumentSetImport::Result;
    auto group = std::move(draft.editor_batches.front());
    draft.editor_batches.pop_front();
    auto problem = document_list_error(draft);
    group.erase(std::remove_if(group.begin(), group.end(), [&](auto row) {
        row->selected = false;
        auto error = problem.empty() ? document_error(*row) : problem;
        if (error.empty()) {
            if (!workspace_.editing_in_nano(row->version, row->path)) return false;
            row->result = Result::Failed;
            row->error = "Already open in nano";
            return true;
        }
        row->conflict(error);
        return true;
    }), group.end());
    if (group.empty()) {
        checkpoint_documents(draft);
        return;
    }
    for (auto row : group) row->starting();
    if (!checkpoint_documents(draft)) return;
    auto receipt = dispatch_editor(draft, group);
    if (receipt == EditorReceipt::Failed) problem = document_list_error(draft);
    for (auto row : group) {
        row->error.clear();
        if (receipt == EditorReceipt::Sent) {
            row->finish(DocumentQueue::Receipt::Opened);
            row->result = Result::Opened;
        } else if (receipt == EditorReceipt::Unknown) row->unconfirmed();
        else {
            row->finish(DocumentQueue::Receipt::Failed);
            if (auto error = problem.empty() ? document_error(*row) : problem; !error.empty()) row->conflict(error);
            else {
                row->result = Result::Failed;
                row->error = "Launch failed";
            }
        }
    }
    checkpoint_documents(draft);
}

namespace {
void queue_editor_batches(DocumentSetImport &draft) {
    using Result = DocumentSetImport::Result;
    std::vector<EditorGroup> documents;
    std::map<decltype(draft.rows.front().key()), size_t> indices;
    for (auto &row : draft.rows) {
        if (!row.selected || !row.in_editor || !row.selectable(draft.report)) continue;
        auto [it, fresh] = indices.emplace(row.key(), documents.size());
        if (fresh) documents.emplace_back();
        documents[it->second].push_back(&row);
    }
    EditorGroup group;
    SzpontDesktop::OpenPositionBatch budget;
    auto flush = [&] {
        if (group.empty()) return;
        draft.editor_batches.emplace_back().swap(group);
        budget = {};
    };
    // Keep all hits of an inode in one receiver, including hard-link aliases.
    for (auto &hits : documents) {
        auto fits = [&] {
            if (!draft.positioned && group.size() >= SzpontDesktop::DocumentLaunch::limit) return false;
            for (auto row : hits)
                if (!budget.add(row->path, row->version, std::max(1L, row->line), std::max(1L, row->column), row->encoding))
                    return false;
            return true;
        };
        if (!fits()) {
            flush();
            budget = {};
            if (!fits()) {
                for (auto row : hits) {
                    row->selected = false;
                    row->result = Result::Failed;
                    row->error = "Select fewer positions for this file";
                }
                budget = {};
                continue;
            }
        }
        group.insert(group.end(), hits.begin(), hits.end());
    }
    flush();
}
} // namespace

void TerminalTabs::insert_documents(const DocumentSetImport &draft) {
    std::vector<std::string> paths;
    for (size_t i = 0; i < draft.rows.size(); ++i) {
        const auto &row = draft.rows[i];
        if (!row.selected) continue;
        auto issue = row.selectable(false) ? document_error(row) : "Document inaccessible";
        if (!issue.empty()) return session_notice("#" + std::to_string(i + 1) + ": " + diagnostic(issue));
        paths.push_back(row.path);
    }
    auto error = document_list_error(draft);
    if (!error.empty()) return session_notice(diagnostic(error));
    const auto &target = draft.target;
    auto view = target.view.lock();
    sync_pane_focus();
    if (!view || view->parent() != this || view->closing() || view->finished() || tabs_.empty() ||
        active_tab_ != target.tab || current() != view || tabs_[active_tab_].panes.front().view != target.first.lock() ||
        target.pane >= tabs_[active_tab_].panes.size() || tabs_[active_tab_].panes[target.pane].view != view)
        return session_notice(msg("Pane closed or moved; select again"));
    view->restore_input_focus();
    auto activity = view->activity();
    if (activity.leader != target.leader || activity.foreground != target.foreground)
        return session_notice(msg("Target changed"));
    if (!view->paste_paths(paths)) session_notice(msg("Path insertion failed"));
}

void TerminalTabs::recheck_document(std::shared_ptr<DocumentSetImport> original, size_t record, int index,
                                    std::string path) {
    if (record >= original->rows.size() || original->rows[record].result != DocumentSetImport::Result::Conflict) return;
    if (dialog_->is_visible()) dialog_->dismiss();
    auto scan = std::make_shared<DocumentSetImport>();
    scan->original = original;
    // An explicit recheck reads just one file, even if the initial batch exhausted its budget.
    scan->read_budget = DocumentSetImport::document_limit;
    scan->record = record;
    scan->return_index = index;
    scan->list = original->list;
    scan->version = original->version;
    scan->list_directory = original->list_directory;
    scan->list_parent = original->list_parent;
    scan->missing_list = original->missing_list;
    scan->base = original->base;
    scan->base_source = original->base_source;
    scan->rooted = original->rooted;
    scan->positioned = true; // Collect a text preview even for files0.
    if (!path.empty() && path.front() != '/')
        path = scan->base.path + (scan->base.path == "/" ? "" : "/") + path;
    scan->replacement = path;
    if (path.empty() || path.size() >= PATH_MAX || !Utf8::valid(path) ||
        std::any_of(path.begin(), path.end(), [](unsigned char c) { return c < 32 || c == 127; }))
        scan->problem = "Invalid path";
    else if (scan->rooted && (!under_prefix(path, scan->base.path) || (path + '/').find("/../") != path.npos))
        scan->problem = "Outside base directory";
    if (scan->problem.empty()) return scan_documents(std::move(scan));
    preview_ = scan;
    review_documents();
}

static std::string conflict_barrier(const DocumentSetImport &scan, const DocumentSetImport::Row &candidate) {
    if (!scan.problem.empty()) return scan.problem;
    if (!candidate.error.empty()) return candidate.error;
    if (!candidate.verified) return "Document inaccessible";
    const auto &original = *scan.original;
    for (const auto &other : original.rows) {
        if (other.result == DocumentSetImport::Result::Opened &&
            (other.path == candidate.path || other.key() == candidate.key())) return "Already open";
        if (!other.selectable(original.report) || other.key() != candidate.key()) continue;
        if (other.version.changes == candidate.version.changes && other.encoding != candidate.encoding)
            return "Conflicting encodings";
        if (!original.positioned || (other.line == candidate.line && other.column == candidate.column)) return "Duplicate";
    }
    return {};
}

void TerminalTabs::review_conflict(int index) {
    auto &scan = *preview_;
    const auto &old = scan.original->rows[scan.record];
    if (!dialog_->is_visible()) {
        add_child(dialog_);
        dialog_->arrange({0, 0, width(), height()});
        dialog_->present(msg("Review current document"), "", msg("Cancel"), {});
    }
    auto describe = [](const auto &row) {
        if (!row.version.filesystem) return std::string(tr("Unavailable"));
        auto encoding = row.encoding.empty() ? row.hint : row.encoding;
        if (encoding.empty()) encoding = tr("Automatic");
        return encoding + (row.bom ? " BOM" : "") + " · " + std::to_string(row.version.filesystem) +
               ":" + std::to_string(row.version.inode) +
               ":" + std::to_string(row.version.generation) + ":" + std::to_string(row.version.changes);
    };
    std::vector<ListEntry> entries{
        {tr("Back"), "#" + std::to_string(old.ordinal) + " · " + reason_text(old.error), {}},
        {tr("Rescan current file"), folder_label(scan.replacement), {}},
        {tr("Locate moved file…"), tr("Base: ") + scan.base.path, {}},
        {tr("Previous version: ") + folder_label(old.source), describe(old) + " " + old.position + " " + old.context, {}}
    };
    if (!scan.problem.empty()) entries.push_back({reason_text(scan.problem), {}, {}});
    else {
        const auto &current = scan.rows.front();
        auto details = current.error.empty() ? describe(current) : reason_text(current.error);
        if (current.error.empty() && old.version.filesystem) {
            auto change = old.version_error(current.version);
            if (!change.empty()) details = reason_text(change) + " · " + details;
        }
        entries.push_back({tr("Current version: ") + folder_label(current.path.empty() ? current.source : current.path),
                           std::move(details), {}});
        for (const auto &row : scan.rows) {
            auto error = conflict_barrier(scan, row);
            if (!error.empty()) entries.push_back({row.position + " · " + reason_text(error), row.context, {}});
            else {
                auto barrier = row.nano_barrier(nano_utf8_locale());
                std::string route = scan.original->editor || barrier ? "SzpontEdit" : "nano";
                if (barrier) route += " · " + std::string(tr(barrier));
                auto action = &row == &current ? std::string(tr("Accept version from beginning")) :
                                                tr("Accept version at ") + row.position;
                entries.push_back({action + " · " + route, row.context, {}});
            }
        }
    }
    repairs_->arrange({0, 0, width(), height()});
    repairs_->set_entries(std::move(entries), index != 0);
    repairs_->set_selected(index);
    repairs_->set_visible(true);
    repairs_->set_focus();
}

void TerminalTabs::select_conflict(int index) {
    auto scan = preview_;
    auto original = scan->original;
    auto back = [this, scan] {
        preview_ = scan->original;
        review_documents(scan->return_index);
    };
    if (index == 0) {
        dialog_->dismiss();
        return back();
    }
    if (session_busy()) return;
    if (index == 1) return recheck_document(original, scan->record, scan->return_index, scan->replacement);
    if (index == 2) {
        dialog_->dismiss();
        set_input_hint(msg("Absolute path or path relative to base"));
        name_input_->set_text(scan->replacement);
        name_input_->set_visible(true);
        submit_input_ = [this, scan](std::string path) {
            recheck_document(scan->original, scan->record, scan->return_index, std::move(path));
        };
        dialog_->present(msg("Locate moved file…"), msg("Base: ") + original->base.path, msg("Review"),
                         [this, submit = submit_input_] { submit(name_input_->text()); }, msg("Back"), back);
        name_input_->set_focus();
        return;
    }
    if (index < 5 || size_t(index - 5) >= scan->rows.size()) return;
    auto &candidate = scan->rows[index - 5];
    auto &old = original->rows[scan->record];
    if (old.result != DocumentSetImport::Result::Conflict || !conflict_barrier(*scan, candidate).empty()) return;
    scan->problem = document_list_error(*original);
    if (scan->problem.empty()) scan->problem = document_error(candidate);
    if (!scan->problem.empty()) return review_conflict(1);
    if (!original->positioned) {
        candidate.line = candidate.column = 0;
        candidate.nano_column = 0;
        candidate.position.clear();
        candidate.zero_width_hit = false;
    }
    // Keep previously repaired selections, but never implicitly include unrelated failures.
    for (auto &row : original->rows)
        if (row.result == DocumentSetImport::Result::Failed) row.selected = false;
    candidate.result = DocumentSetImport::Result::Resolved;
    candidate.selected = true;
    candidate.queued = old.queued;
    candidate.ordinal = old.ordinal;
    candidate.attempts = old.attempts;
    candidate.in_editor = original->editor || candidate.nano_barrier(nano_utf8_locale());
    auto previous = std::move(old);
    old = std::move(candidate);
    if (!save_document_review(*original)) {
        candidate = std::move(old);
        old = std::move(previous);
        scan->problem = "Cannot sync document queue.";
        return review_conflict(1);
    }
    dialog_->dismiss();
    back();
}

void TerminalTabs::review_documents(int index) {
    auto &draft = *preview_;
    if (draft.original) return review_conflict(index);
    if (!dialog_->is_visible()) {
        add_child(dialog_);
        dialog_->arrange({0, 0, width(), height()});
        dialog_->present(draft.recovering ? msg("Unfinished documents") : draft.editor ? msg("SzpontEdit launch report") :
                         draft.report ? msg("Document launch report") : msg("Document list"), "", msg("Cancel"), {});
    }
    using Result = DocumentSetImport::Result;
    size_t selected = 0, unavailable = 0, opened = 0, failed = 0, conflicts = 0;
    std::map<decltype(draft.rows.front().key()), size_t> counts;
    for (auto &row : draft.rows) {
        selected += row.selected;
        if (row.selected) ++counts[row.key()];
        conflicts += row.result == Result::Conflict;
        unavailable += !row.error.empty() && row.result == Result::Unattempted;
        opened += row.result == Result::Opened;
        failed += row.result == Result::Failed;
    }
    auto capacity = document_capacity();
    size_t terminals = 0;
    const bool utf8 = nano_utf8_locale();
    for (auto &row : draft.rows) {
        if (!draft.report) row.in_editor = row.nano_barrier(utf8) || counts[row.key()] > 1;
        else if (row.selectable(true) && (row.nano_barrier(utf8) || counts[row.key()] > 1)) row.in_editor = true;
        if (row.selected && !row.in_editor) ++terminals;
    }
    std::vector<ListEntry> entries;
    auto action = (draft.recovering ? tr("Resume ") : draft.report ? tr("Retry ") : tr("Open ")) + std::to_string(selected);
    auto route = terminals && terminals < selected ? " · nano + SzpontEdit" :
                 terminals ? tr(" in nano") : selected ? tr(" in SzpontEdit") : "";
    entries.push_back({action + route, "nano: " + std::to_string(terminals) + " · SzpontEdit: " + std::to_string(selected - terminals) +
                       " · " + (terminals > capacity ? tr("Tab limit · ") : "") + std::to_string(capacity) + tr(" free"), {}});
    if (!draft.report) entries.push_back({action + tr(" in SzpontEdit"), draft.journal_failed ?
        tr("Document queue busy or changed. Review it again.") : draft.list, {}});
    const auto &target = draft.target;
    if (draft.report)
        entries.push_back({tr("Opened ") + std::to_string(opened) + tr(", failed ") + std::to_string(failed),
                           tr("Conflicts: ") + std::to_string(conflicts) + " · " + std::to_string(unavailable) +
                           tr(" unavailable") + " · " + draft.list, {}});
    else if (target.tab >= 0)
        entries.push_back({tr("Insert paths without Enter"), tr("Tab ") + std::to_string(target.tab + 1) +
                           tr(" / Pane ") + std::to_string(target.pane + 1), {}});
    else entries.push_back({draft.list, {}, {}});
    entries.push_back({tr("Clear selection"), tr("Select a row to toggle"), {}});
    entries.push_back({draft.recovering ? tr("Select ready up to limit") : draft.editor ? tr("Select failed") : draft.report ? tr("Select failed up to limit") : tr("Select first position per file"),
                       draft.report ? "" : std::to_string(unavailable + conflicts) + tr(" unavailable"), {}});
    if (draft.positioned && !draft.report) entries.push_back({tr("Select all positions"), {}, {}});
    entries.push_back({tr("Base: ") + draft.base.path, draft.versioned_input ? "SZPOS1" : draft.positioned ? "positions0" : "files0", {}});
    entries.push_back({tr("Cancel"), {}, {}});
    if (draft.queue_revision.filesystem) entries.push_back({tr("Discard document queue…"), draft.list, {}});
    for (const auto &row : draft.rows) {
        auto label = std::to_string(row.ordinal) + (!row.selectable(draft.report) ? "  " : row.selected ? " [x] " : " [ ] ");
        if (!row.position.empty()) label += row.position + "  ";
        auto status = reason_text(row.error);
        if (row.result == Result::Opened) status = tr("Opened");
        else if (row.result == Result::Conflict) {
            label += tr("Recheck document… ");
            status = tr("Conflict: ") + status;
        }
        else if (row.result == Result::Resolved) status = draft.report ? tr("Waiting") : tr("Version accepted");
        else if (row.result == Result::Failed) status = tr("Retry: ") + status;
        else if (status.empty() && row.duplicate) status = tr("Duplicate");
        else if (status.empty() && draft.report) status = tr("Skipped");
        else if (status.empty() && row.another_position) status = tr("Another position");
        if (!row.encoding.empty() && (row.error != "Binary data" || row.bom)) {
            if (!status.empty()) status += " · ";
            if (row.queued && !row.verified) status += row.in_editor ? "SzpontEdit · " : "nano · ";
            else if (row.verified && !row.duplicate && row.result != Result::Conflict) {
                if (row.in_editor) {
                    status += "SzpontEdit · ";
                    if (auto reason = row.nano_barrier(utf8)) status += std::string(tr(reason)) + " · ";
                } else {
                    status += "nano";
                    if (draft.positioned && row.nano_column != size_t(row.column)) status += " " + row.nano_position();
                    status += " · ";
                }
            }
            status += row.encoding;
            if (row.bom) status += " BOM";
            if (row.verified && !row.context.empty()) status += " · " + row.context;
        }
        if (!row.attempts.empty()) {
            status += " · " + std::string(tr("Attempts: ")) + std::to_string(row.attempts.size());
            const auto &last = row.attempts.back();
            status += last.editor ? " · SzpontEdit: " : " · nano: ";
            status += last.receipt == DocumentQueue::Receipt::Opened ? tr("Opened") :
                      last.receipt == DocumentQueue::Receipt::Failed ? tr("Launch failed") :
                      tr("Launch unconfirmed; check for an open editor");
        }
        label += folder_label(row.source);
        if (!row.path.empty() && row.version.filesystem && row.source != row.path) label += " → " + row.path;
        entries.push_back({std::move(label), status, {}});
    }
    repairs_->arrange({0, 0, width(), height()});
    repairs_->set_entries(std::move(entries), index != 0);
    repairs_->set_selected(index);
    repairs_->set_visible(true);
    repairs_->set_focus();
}

void TerminalTabs::select_document(int index) {
    auto draft = preview_;
    if (draft->original) return select_conflict(index);
    const int insert = draft->report ? 1 : 2, clear = insert + 1, first = clear + 1;
    const int base = first + 1 + (draft->positioned && !draft->report);
    if (index < 0 || index == base || (index == insert && (draft->report || draft->target.tab < 0))) return;
    if (index == base + 1) return dialog_->dismiss();
    if (index == base + 2 && draft->queue_revision.filesystem) return discard_documents(draft);
    if (index <= insert) {
        size_t count = std::count_if(draft->rows.begin(), draft->rows.end(), [](auto &r) { return r.selected; });
        if (!count || session_busy()) return review_documents(index);
        if (index == 0) {
            auto terminals = std::count_if(draft->rows.begin(), draft->rows.end(), [](auto &r) { return r.selected && !r.in_editor; });
            if (size_t(terminals) > document_capacity()) return review_documents(index);
        }
        dialog_->dismiss();
        if (index == insert) return insert_documents(*draft);
        if (!claim_documents(*draft)) return launch_error(msg("Document queue busy or changed. Review it again."));
        if (index == 1) {
            draft->editor = true;
            for (auto &row : draft->rows) if (row.selected) row.in_editor = true;
        }
        for (auto &row : draft->rows) if (row.queued && !row.selected &&
            row.result == DocumentSetImport::Result::Unattempted) {
            row.result = DocumentSetImport::Result::Resolved;
            row.in_editor = draft->editor || row.nano_barrier(nano_utf8_locale());
        }
        draft->cancelled = false;
        draft->journal_failed = false;
        workspace_.checked_documents = true;
        DocumentSetImport check;
        if (!DocumentQueue::decode(DocumentQueue::encode(*draft), check) || !checkpoint_documents(*draft)) {
            draft->lease.reset();
            return launch_error(msg("Cannot sync document queue."));
        }
        queue_editor_batches(*draft);
        draft->cursor = 0;
        launching_ = std::move(draft);
        dialog_->present(msg("Opening documents…"), msg("Cancel keeps pending documents for later."), msg("Cancel"), {});
        return next_document();
    }
    if (index < base) {
        size_t remaining = draft->report && !draft->editor ? document_capacity() : draft->rows.size();
        for (auto &row : draft->rows) {
            row.selected = index != clear && (remaining || row.in_editor) && row.selectable(draft->report) &&
                           (draft->report || index != first || !row.another_position);
            if (row.selected && !row.in_editor) --remaining;
        }
    } else {
        auto record = size_t(index - base - 2 - bool(draft->queue_revision.filesystem));
        if (record >= draft->rows.size()) return;
        auto &row = draft->rows[record];
        if (row.result == DocumentSetImport::Result::Conflict && !session_busy())
            return recheck_document(draft, record, index, row.source);
        if (!row.selectable(draft->report)) return;
        row.selected = !row.selected;
    }
    review_documents(index);
}

void TerminalTabs::next_document() {
    auto &batch = *launching_;
    if (batch.cancelled || close_after_spawn_ || batch.journal_failed) {
        batch.editor_batches.clear();
        for (auto &row : batch.rows) if (row.selected && row.selectable(batch.report)) {
            // No handoff was attempted. Preserve any earlier failure receipt.
            row.selected = false;
            if (row.result == DocumentSetImport::Result::Unattempted)
                row.result = DocumentSetImport::Result::Resolved;
        }
        batch.cursor = batch.rows.size();
    } else if (!batch.editor_batches.empty()) {
        open_editor_batch(batch);
        // Yield between receivers so Cancel can stop the remaining launches.
        Application::instance()->set_timeout(0, [weak = weak_from_this()] {
            auto owner = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
            if (owner && owner->launching_) owner->next_document();
        });
        return;
    }
    while (batch.cursor < batch.rows.size()) {
        auto &row = batch.rows[batch.cursor++];
        if (!row.selected || row.in_editor || !row.selectable(batch.report)) continue;
        row.selected = false;
        row.error = document_list_error(batch);
        if (row.error.empty()) row.error = document_error(row);
        if (!row.error.empty()) {
            row.result = DocumentSetImport::Result::Conflict;
            std::fprintf(stderr, "szponterm: record %zu: %s\n", row.ordinal, row.error.c_str());
            continue;
        }
        if (workspace_.editing_in_nano(row.version, row.path)) {
            row.result = DocumentSetImport::Result::Failed;
            row.error = "Already open in nano";
            continue;
        }
        if (!document_capacity()) {
            row.result = DocumentSetImport::Result::Failed;
            row.error = "Tab limit reached";
            continue;
        }
        if (auto reason = row.nano_barrier(nano_utf8_locale())) {
            // Region settings may have changed while another PTY started.
            row.in_editor = true;
            row.result = DocumentSetImport::Result::Failed;
            row.error = reason;
            continue;
        }
        std::vector<std::string> args{"/bin/nano", "-L"};
        // getopt consumes -- before nano parses +line,cell as an operand.
        // Pin tab stops and prevent nanorc from changing newline conversion.
        if (batch.positioned) args.insert(args.end(), {"-I", "-T8"});
        args.push_back("--");
        if (batch.positioned) args.push_back(row.nano_position());
        args.push_back(row.path);
        auto title = batch.title.empty() ? row.path.substr(row.path.rfind('/') + 1) : batch.title;
        row.starting();
        if (!checkpoint_documents(batch)) break;
        row.error = document_list_error(batch);
        if (row.error.empty()) row.error = document_error(row);
        if (!row.error.empty()) {
            row.finish(DocumentQueue::Receipt::Failed);
            row.result = DocumentSetImport::Result::Conflict;
            if (!checkpoint_documents(batch)) break;
            continue;
        }
        return start_tab(args, title, batch.base);
    }
    auto done = std::move(launching_);
    if (checkpoint_documents(*done) && !remaining_documents(*done)) {
        done->journal_failed = !done->lease->erase();
        done->queue_revision = {};
    }
    done->lease.reset();
    if (!done->cancelled && dialog_->is_visible()) dialog_->dismiss();
    if (close_after_spawn_) {
        close_after_spawn_ = false;
        return close_window();
    }
    if (done->journal_failed) {
        document_report_.reset();
        return launch_error(msg("Cannot sync document queue."));
    }
    if (std::any_of(done->rows.begin(), done->rows.end(), [](const auto &row) {
            return !row.error.empty() || row.result == DocumentSetImport::Result::Resolved;
        })) {
        done->report = true;
        for (auto &row : done->rows) row.selected = row.result == DocumentSetImport::Result::Failed;
        document_report_ = done;
        if (!dialog_->is_visible()) {
            preview_ = done;
            review_documents();
        }
    } else if (document_report_ == done) document_report_.reset();
}

void TerminalTabs::add_tab(const std::vector<std::string> &command, const std::string &title, int completion) {
    if (closing_window_ || dialog_->is_visible() || pending_ || !restore_dirs_.empty() || !reopening_.empty()) {
        if (completion >= 0) {
            NanoCompletion::send(completion, NanoCompletion::Failed);
            close(completion);
        }
        return;
    }
    std::string directory;
    if (command.empty() && !tabs_.empty()) directory = current()->working_directory();
    start_tab(command, title, {directory}, {}, completion);
}

void TerminalTabs::queue_history(std::shared_ptr<HistoryOperation> operation) {
    if (!workspace_.history) workspace_.history = std::make_shared<ClosedTabQueue>();
    auto &queue = *workspace_.history;
    if (operation->edit != HistoryEdit::Inspect && operation->edit != HistoryEdit::Check) queue.notified = false;
    if (operation->edit == HistoryEdit::Clear || operation->edit == HistoryEdit::Disable) {
        // Only the worker owns the in-flight operation. Its publication, if
        // any, will be covered by the following generation change.
        auto &pending = queue.pending;
        if (queue.failed && pending.front()->edit == HistoryEdit::Add) queue.failed = false;
        pending.erase(std::remove_if(pending.begin(), pending.end(), [](const auto &item) {
            return item->edit == HistoryEdit::Add;
        }), pending.end());
    }
    if (operation->edit == HistoryEdit::Add) {
        // A menu/undo request may already be queued behind the generation
        // lookup that just completed. Make it observe the completed close.
        auto before = std::find_if(queue.pending.begin(), queue.pending.end(), [](const auto &job) {
            return job->edit == HistoryEdit::Inspect || job->edit == HistoryEdit::Reopen;
        });
        queue.pending.insert(before, std::move(operation));
    } else if (!queue.failed || operation->edit != HistoryEdit::Reopen) queue.pending.push_back(std::move(operation));
    if (!queue.timer) queue.timer = Application::instance()->set_interval(20, [workspace = &workspace_] {
        pump_history(*workspace);
    });
}

void TerminalTabs::pump_history(Workspace &workspace) {
    auto &queue = *workspace.history;
    if (queue.active) {
        if (!queue.active->done.load()) return;
        pthread_join(queue.worker, nullptr);
        auto item = std::move(queue.active);
        if (item->complete) item->complete(*item);
        else if (!item->success) queue.fail(std::move(item));
        else {
            for (auto &[owner, window] : workspace.windows)
                if (owner->closed_tabs_) owner->hide_sessions();
            if (item->settled) item->settled(true);
        }
    }
    if (queue.pending.empty()) {
        Application::instance()->cancel_timer(queue.timer);
        queue.timer = 0;
        for (auto &[owner, window] : workspace.windows)
            if (owner->waiting_history_) owner->finish_retire();
        return;
    }
    auto next = queue.pending.begin();
    if (queue.failed) {
        // Keep the privacy controls accessible even with a failed add.
        next = std::find_if(next, queue.pending.end(), [](const auto &job) {
            return job->edit == HistoryEdit::Inspect || job->edit == HistoryEdit::Check || job->edit == HistoryEdit::Claim ||
                   job->edit == HistoryEdit::PlanRepair || job->edit == HistoryEdit::Repair;
        });
        if (next != queue.pending.end() && ((*next)->edit == HistoryEdit::Claim || (*next)->edit == HistoryEdit::Repair)) {
            auto cancelled = *next;
            queue.pending.erase(next);
            cancelled->complete(*cancelled);
            return;
        }
    }
    if (next == queue.pending.end()) {
        if (auto prompt = queue.prompt.lock(); prompt && prompt->is_visible()) return;
        if (queue.notified) return;
        for (auto &[owner, window] : workspace.windows) {
            if (owner->dialog_->is_visible() || owner->write_ || owner->pending_ ||
                (owner->closing_window_ && !owner->waiting_history_)) continue;
            owner->hide_sessions();
            queue.notified = true;
            queue.prompt = owner->dialog_;
            auto failed = queue.pending.front();
            auto resolve = [&queue, failed](bool skip) {
                if (!queue.failed || queue.pending.front() != failed) return;
                if (skip) queue.pending.pop_front();
                queue.failed = false;
                if (skip && failed->settled) failed->settled(false);
            };
            owner->add_child(owner->dialog_);
            owner->dialog_->arrange({0, 0, owner->width(), owner->height()});
            owner->dialog_->present(msg("Closed tab history not saved"),
                failed->settled ? msg("Retry saves only the result. No shell will restart.\nSkipping leaves unconfirmed tabs for review.") :
                msg("Could not confirm the change on disk.\nRetry or skip this change. Closed processes stay closed."),
                msg("Retry"), [resolve] { resolve(false); }, msg("Skip change"), [resolve] { resolve(true); });
            return;
        }
        return;
    }
    if (!(*next)->ready) return;
    queue.active = std::move(*next);
    queue.pending.erase(next);
    queue.active->done = false;
    if (pthread_create(&queue.worker, nullptr, [](void *context) -> void * {
        auto &job = *static_cast<HistoryOperation *>(context);
        job.success = job.execute();
        job.done = true;
        return nullptr;
    }, queue.active.get())) {
        auto item = std::move(queue.active);
        if (item->complete) item->complete(*item);
        else queue.fail(std::move(item));
    }
}

void TerminalTabs::read_closed(HistoryEdit edit, std::function<void(TerminalTabs &, HistoryOperation &)> callback) {
    auto job = std::make_shared<HistoryOperation>(edit);
    if (edit == HistoryEdit::Inspect) job->choices = marked_;
    job->complete = [weak = weak_from_this(), callback = std::move(callback)](HistoryOperation &result) {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (self && !self->closing_window_) callback(*self, result);
    };
    queue_history(std::move(job));
}

void TerminalTabs::show_history() {
    if (closing_window_ || tabs_.empty() || dialog_->is_visible() || session_busy()) return;
    cancel_drag();
    hide_sessions();
    read_closed(HistoryEdit::Inspect, [](TerminalTabs &self, HistoryOperation &job) {
        if (self.dialog_->is_visible() || self.session_busy() || self.tabs_.empty()) return;
        if (!job.success) return self.session_notice(msg("Cannot read private tab history."));
        self.history_version_ = job.version;
        self.availability_ = std::move(job.availability);
        self.reviewing_history_ = false;
        self.display_history(std::move(job.snapshot));
    });
}

void TerminalTabs::display_history(ClosedTabHistory history, int selected) {
    // An asynchronous history read can finish after the move picker opened.
    if (!pane_targets_.empty() || !actions_.empty()) return;
    std::vector<ListEntry> rows;
    for (auto it = marked_.begin(); it != marked_.end();) {
        if (std::none_of(history.entries.begin(), history.entries.end(), [&](const auto &e) {
                return e.matches(it->second);
            })) it = marked_.erase(it);
        else ++it;
    }
    if (!history.entries.empty()) {
        rows.push_back({tr("Restore selected / retry"), std::to_string(marked_.size()), {}});
        rows.push_back({reviewing_history_ ? tr("Back to selection") : tr("Change folder or forget a tab…"), {}, {}});
        rows.push_back({tr("Repair moved folders…"), tr("Map a directory tree"), {}});
    }
    for (auto it = history.entries.rbegin(); it != history.entries.rend(); ++it) {
        auto mark = marked_.find(it->id);
        bool checked = mark != marked_.end();
        const auto &item = checked ? mark->second : *it;
        const auto &pane = *std::find_if(item.panes.begin(), item.panes.end(), [](const auto &p) { return p.slot.focused; });
        std::string path = valid_name(pane.path) ? pane.path : tr("[Non-text folder name]");
        if (!pane.name.empty()) path = pane.name + " — " + path;
        if (item.panes.size() > 1) path = std::to_string(item.panes.size()) + tr(" panes: ") + path;
        auto status = availability_.at(item.id).description().text();
        if (status.empty()) status = item.failure.empty() ? tr("Ready") :
            valid_name(item.failure) ? tr("Retry: ") + reason_text(item.failure) : tr("Launch failed");
        rows.push_back({(checked ? "[x] " : "[ ] ") + std::to_string(item.position + 1) + "  " + path, status, {}});
    }
    if (history.enabled) {
        rows.push_back({tr("Clear closed tabs…"), std::to_string(history.entries.size()), {}});
        rows.push_back({tr("Disable history and clear…"), {}, {}});
    } else rows.push_back({tr("Enable closed tab history…"), tr("Off"), {}});
    menu_job_.reset();
    closed_tabs_ = std::move(history);
    layout_tabs(false);
    sessions_->set_entries(std::move(rows), sessions_->is_visible());
    sessions_->set_selected(selected);
    sessions_->set_visible(true);
    sessions_->set_focus();
}

void TerminalTabs::review_closed(HistoryEntry entry, const PromptText &problem, size_t index) {
    const auto &pane = entry->panes[index];
    auto path = valid_name(pane.path) ? pane.path : msg("[Non-text folder name]");
    auto forget = [this, entry] { forget_closed(entry); };
    if (entry->owner) {
        // A crash can leave the outcome unknowable. Never replay a claim on
        // startup or Ctrl+Shift+T, even if the claiming process disappeared.
        if (entry->owner != uint64_t(getpid()) && !kill(pid_t(entry->owner), 0))
            return session_notice(msg("Another terminal is restoring this tab."));
        dialog_->present(msg("Unconfirmed restore"), path + msg("\nA shell may already have started. Start another?"),
            msg("Start again"), [this, entry] {
                if (session_busy()) return;
                reopening_ = {*entry};
                reopen_failed_ = false;
                reopen_next();
            }, msg("Forget tab"), forget);
        return;
    }
    bool reviewing = reviewing_history_;
    auto detail = problem.en.empty() && valid_name(entry->failure) ? diagnostic(entry->failure) : problem;
    dialog_->present(msg("Closed tab ") + std::to_string(entry->position + 1) + msg(", pane ") + std::to_string(index + 1), path + "\n" + detail,
        msg("Change folder"), [this, entry, index] {
            history_picker_ = terminal_picker("Choose working directory", false, home_directory(), &window_);
            history_picker_->choose_directory().connect([weak = weak_from_this(), entry, index](const std::string &path, file_version_t token) {
                auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
                if (!self || self->closing_window_ || self->session_busy()) return;
                SessionDirectory dir{path, token};
                if (!token.filesystem || !token.generation || path.empty() || path.front() != '/' ||
                    !valid_name(path) || !prepare_directory(dir).empty())
                    return self->session_notice(msg("The chosen directory changed or is unavailable."));
                auto &choice = self->marked_[entry->id];
                choice = *entry;
                choice.panes[index].path = path;
                choice.panes[index].identity = token;
                choice.failure.clear();
                self->show_history();
            });
            history_picker_->show();
        }, reviewing_history_ ? msg("Forget tab") : msg("Skip"), [this, forget, entry, reviewing] {
            if (reviewing) return forget();
            marked_.erase(entry->id);
            show_history();
        });
    reviewing_history_ = false;
}

void TerminalTabs::select_history(int index) {
    if (session_busy() || index < 0) return;
    auto history = std::move(*closed_tabs_);
    int count = int(history.entries.size());
    if (count && index == 2) {
        hide_sessions();
        return read_closed(HistoryEdit::PlanRepair, [](TerminalTabs &self, HistoryOperation &result) {
            if (self.dialog_->is_visible() || self.session_busy() || self.tabs_.empty()) return;
            if (!result.success) return self.session_notice(msg("Cannot read private tab history."));
            if (result.plan.repairs.empty()) return self.session_notice(msg("No unavailable closed tab folders to map."));
            auto job = std::make_shared<SessionWrite>();
            job->closed_repair = std::make_shared<HistoryOperation>(HistoryEdit::Repair, result.snapshot.generation);
            job->closed_repair->snapshot = std::move(result.snapshot);
            job->restore = std::move(result.plan);
            self.review_directories(job);
        });
    }
    if (count && index == 1) {
        reviewing_history_ = !reviewing_history_;
        return display_history(std::move(history), index);
    }
    if (count && index == 0) {
        hide_sessions();
        if (marked_.empty()) return session_notice(msg("Select closed tabs first. Choose a missing folder to repair it."));
        // Undo closes in reverse order. Equal strip positions then reproduce
        // the original order, including consecutive closes at the same slot.
        for (const auto &e : history.entries) {
            auto mark = marked_.find(e.id);
            if (mark != marked_.end() && e.matches(mark->second)) reopening_.push_back(mark->second);
        }
        reviewing_history_ = reopen_failed_ = false;
        return reopen_next();
    }
    if (count && index < count + 3) {
        auto entry = std::make_shared<ClosedTab>(history.entries[count + 2 - index]);
        auto mark = marked_.find(entry->id);
        if (mark != marked_.end()) *entry = mark->second;
        size_t pane = 0;
        auto problem = closed_problem(*entry, &pane);
        if (reviewing_history_ || !problem.empty()) {
            hide_sessions();
            return review_closed(entry, problem.description(), pane);
        }
        if (mark == marked_.end()) marked_[entry->id] = *entry;
        else {
            marked_.erase(mark);
            availability_[entry->id] = closed_problem(history.entries[count + 2 - index]);
        }
        return display_history(std::move(history), index);
    }
    hide_sessions();
    if (count) index -= 3;
    if (index > count + int(history.enabled)) return;
    bool enable = !history.enabled, disable = index > count;
    auto edit = enable ? HistoryEdit::Enable : disable ? HistoryEdit::Disable : HistoryEdit::Clear;
    dialog_->present(enable ? msg("Enable closed tab history?") : disable ? msg("Disable closed tab history?") : msg("Clear closed tabs?"),
        enable ? msg("Remember folders and tab positions across sessions.") : msg("Remove all closed tabs from history in every window."),
        enable ? msg("Enable") : disable ? msg("Disable") : msg("Clear"), [this, edit, generation = history.generation] {
            queue_history(std::make_shared<HistoryOperation>(edit, generation));
        });
}

void TerminalTabs::forget_closed(const HistoryEntry &entry) {
    auto job = std::make_shared<HistoryOperation>(HistoryEdit::Remove, entry->generation);
    job->entry = *entry;
    queue_history(std::move(job));
}

void TerminalTabs::reopen_tab() {
    if (closing_window_ || dialog_->is_visible() || session_busy()) return;
    cancel_drag();
    hide_sessions();
    read_closed(HistoryEdit::Reopen, [](TerminalTabs &self, HistoryOperation &job) {
        if (self.dialog_->is_visible() || self.session_busy() || self.tabs_.empty()) return;
        if (!job.success) return self.session_notice(msg("Cannot read private tab history."));
        if (!job.snapshot.enabled) return self.session_notice(msg("Closed tab history is disabled."));
        if (job.snapshot.entries.empty()) return self.session_notice(msg("No recently closed tabs."));
        auto entry = std::make_shared<ClosedTab>(job.snapshot.entries.back());
        size_t pane = 0;
        auto problem = closed_problem(*entry, &pane);
        if (!problem.empty()) return self.review_closed(entry, problem.description(), pane);
        self.reopening_ = {*entry};
        self.reopen_failed_ = false;
        self.reopen_next();
    });
}

void TerminalTabs::reopen_next() {
    if (close_after_spawn_) {
        reopening_.clear();
        close_after_spawn_ = false;
        return close_window();
    }
    if (reopening_.empty()) {
        if (reopen_failed_) show_history();
        return;
    }
    auto job = std::make_shared<HistoryOperation>(HistoryEdit::Claim, reopening_.back().generation);
    job->entry = reopening_.back();
    job->complete = [weak = weak_from_this()](HistoryOperation &result) {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self || self->closing_window_) return;
        if (!result.success) {
            self->reopening_.clear();
            if (self->close_after_spawn_) return self->reopen_next();
            return self->session_notice(msg("Could not reserve the tab. Review closed tab history before retrying."));
        }
        if (!result.claimed) {
            self->reopening_.pop_back();
            self->reopen_failed_ = true;
            return self->reopen_next();
        }
        auto entry = std::make_shared<ClosedTab>(result.entry);
        size_t total = 0;
        for (const auto &[owner, window] : self->workspace_.windows)
            if (!owner->closing_window_ && owner->set_ == self->set_)
                total += owner->all_panes().size() + bool(owner->pending_);
        if (!self->set_ && !self->workspace_.isolated)
            for (const auto &layout : self->workspace_.closed) total += layout.dirs.size();
        if (total + entry->panes.size() > max_tabs) return self->finish_reopen(entry, "Session limit: 128 panes");
        if (self->close_after_spawn_ || self->pending_ || self->write_ || self->dialog_->is_visible())
            return self->finish_reopen(entry, "Window busy");
        // Check the entire split before starting its first shell. Each launch
        // still verifies its own directory against the approved identity.
        for (const auto &pane : entry->panes) {
            SessionDirectory dir{pane.path, pane.identity};
            auto error = prepare_directory(dir);
            if (!error.empty()) return self->finish_reopen(entry, error);
        }
        self->reopen_pane(entry);
    };
    queue_history(std::move(job));
}

void TerminalTabs::reopen_pane(HistoryEntry entry) {
    if (staged_panes_.size() < entry->panes.size()) {
        const auto &pane = entry->panes[staged_panes_.size()];
        SessionDirectory dir{pane.path, pane.identity};
        dir.slot = pane.slot;
        dir.name = pane.name;
        auto error = prepare_directory(dir);
        if (!error.empty()) return finish_reopen(entry, error);
        return start_tab({}, {}, std::move(dir), entry);
    }
    // Publish only after all exec handshakes. No intermediate tree is interactive.
    for (const auto &[view, dir] : staged_panes_)
        if (view->finished()) return finish_reopen(entry, "Shell exited during restore");
    for (auto &[view, dir] : staged_panes_) {
        if (!dir.name.empty()) names_[view.get()] = dir.name;
        shell_dirs_[view.get()] = std::move(dir);
        attach_tab(std::move(view), true, true);
    }
    switch_tab(int(tabs_.size()) - 1);
    move_active(entry->position);
    finish_reopen(entry, {});
}

void TerminalTabs::finish_reopen(HistoryEntry entry, std::string failure) {
    // Unattached widgets own their PTYs; destruction runs session shutdown and reaping.
    staged_panes_.clear();
    auto job = std::make_shared<HistoryOperation>(failure.empty() ? HistoryEdit::Remove : HistoryEdit::Failed,
                                                  entry->generation);
    job->entry = *entry;
    marked_.erase(entry->id);
    if (!failure.empty()) {
        job->entry.failure = valid_name(failure) ? failure : "Shell launch failed";
        // Only the persisted failure (same revision, released claim) can
        // survive display_history's snapshot check and be retried as a batch.
        auto &retry = marked_[entry->id];
        retry = job->entry;
        retry.owner = 0;
        reopen_failed_ = true;
    }
    // Persistence retries retain only this result. Do not advance the batch
    // until the result has been merged into the latest history generation.
    job->settled = [weak = weak_from_this()](bool saved) {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self || self->closing_window_) return;
        self->reopening_.pop_back();
        if (!saved) {
            self->reopening_.clear();
            self->reopen_failed_ = true;
        }
        self->reopen_next();
    };
    queue_history(std::move(job));
}

void TerminalTabs::start_tab(const std::vector<std::string> &command, const std::string &title,
                             SessionDirectory directory, HistoryEntry reopening, int completion) {
    struct Receipt {
        int fd;
        explicit Receipt(int value) : fd(value) {}
        ~Receipt() { if (fd >= 0) close(fd); }
        void finish(NanoCompletion::Event event, int code = 0) {
            if (fd < 0) return;
            NanoCompletion::send(fd, event, code);
            close(fd);
            fd = -1;
        }
    };
    auto receipt = completion >= 0 ? std::make_shared<Receipt>(completion) : nullptr;
    auto tab = std::make_shared<TerminalWidget>();
    TerminalProfiles::instance().refresh();
    directory.launch_shell = TerminalProfiles::instance().current().shell;
    int top = tab_bar_visible(true) ? ui_px(36) : 0;
    tab->arrange({0, top, width(), std::max(0, height() - top)});
    pending_ = tab;
    std::optional<file_version_t> approved;
    if (reopening || merging_ || launching_ || project_launch_) approved = directory.identity;
    if (launching_) {
        // Reserve before the asynchronous PTY handshake. Other windows may
        // dispatch a hard-link alias before the exec receipt arrives.
        const auto &row = launching_->rows[launching_->cursor - 1];
        workspace_.nano_writers.push_back({tab, row.version, row.path});
    }
    tab->start_async(command, title, directory.path, [weak = weak_from_this(), shell = command.empty(),
                                                      reopening, directory, receipt](bool ok) mutable {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self || !self->pending_) return;
        auto tab = std::move(self->pending_);
        if (auto batch = self->project_launch_) {
            auto &row = batch->rows[batch->cursor - 1];
            if (ok) {
                row.opened = true;
                row.failed = false;
                ++batch->opened;
                // Split only a single-pane tab created by this batch, and only
                // after both PTYs started. Focus may have moved in the meantime.
                int split = -1;
                using Placement = ProjectImport::Placement;
                if (batch->placement != Placement::Tabs) {
                    if (auto first = batch->pair.lock()) {
                        for (size_t i = 0; i < self->tabs_.size(); ++i) {
                            auto &group = self->tabs_[i];
                            if (group.panes.size() != 1 || group.selected != first || first->closing()) continue;
                            directory.slot = split_slot(group.panes.front().slot, batch->placement == Placement::Columns);
                            split = int(i);
                            break;
                        }
                    }
                    if (split < 0) batch->pair = tab;
                    else batch->pair.reset();
                }
                self->shell_dirs_[tab.get()] = std::move(directory);
                self->attach_tab(std::move(tab), true, false, split);
                return self->next_project_folder();
            }
            row.error = tab->start_error().empty() ? "Shell launch failed" : tab->start_error();
            self->pending_ = std::move(tab);
            Application::instance()->set_timeout(0, [weak] {
                auto owner = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
                if (!owner || !owner->project_launch_) return;
                owner->pending_.reset();
                owner->next_project_folder();
            });
            return;
        }
        if (auto batch = self->launching_) {
            auto &row = batch->rows[batch->cursor - 1];
            if (ok) {
                row.finish(DocumentQueue::Receipt::Opened);
                row.result = DocumentSetImport::Result::Opened;
                checkpoint_documents(*batch);
                self->attach_tab(std::move(tab), false);
                return self->next_document();
            }
            const bool uncertain = errno == EPROTO || errno == ETIMEDOUT;
            if (!uncertain) row.finish(DocumentQueue::Receipt::Failed);
            row.error = document_list_error(*batch);
            if (row.error.empty()) row.error = document_error(row);
            if (uncertain) row.unconfirmed();
            else if (!row.error.empty()) row.result = DocumentSetImport::Result::Conflict;
            else {
                row.result = DocumentSetImport::Result::Failed;
                row.error = tab->start_error().empty() ? "Nano launch failed" : tab->start_error();
            }
            checkpoint_documents(*batch);
            std::fprintf(stderr, "szponterm: record %zu: %s\n", row.ordinal, row.error.c_str());
            // Immediate PTY failures must not recurse through the entire list.
            self->pending_ = std::move(tab);
            Application::instance()->set_timeout(0, [weak] {
                auto owner = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
                if (!owner || !owner->launching_) return;
                owner->pending_.reset();
                owner->next_document();
            });
            return;
        }
        // The widget (and its PTY) can move between panes and windows.
        if (receipt && !ok) receipt->finish(NanoCompletion::Failed);
        if (receipt && ok) {
            NanoCompletion::send(receipt->fd, NanoCompletion::Started);
            tab->process_exited.connect([receipt](int status) {
                if (status >= 0 && WIFEXITED(status)) receipt->finish(NanoCompletion::Exited, WEXITSTATUS(status));
                else if (status >= 0 && WIFSIGNALED(status)) receipt->finish(NanoCompletion::Signaled, WTERMSIG(status));
                else receipt->finish(NanoCompletion::Lost);
            });
        }
        if (self->merging_) {
            auto &plan = self->merging_->restore;
            auto &row = plan.repairs[plan.launch_rows[self->restore_index_ - 1]];
            if (ok) {
                row.failure.clear();
                if (!directory.name.empty()) self->names_[tab.get()] = directory.name;
                self->shell_dirs_[tab.get()] = std::move(directory);
                self->attach_tab(std::move(tab), true, true);
            } else row.failure = tab->start_error().empty() ? "Shell launch failed" : tab->start_error();
            Application::instance()->set_timeout(0, [weak] {
                if (auto owner = std::dynamic_pointer_cast<TerminalTabs>(weak.lock())) owner->restore_next();
            });
            return;
        }
        if (reopening) {
            if (!ok) return self->finish_reopen(reopening, tab->start_error().empty() ? "Shell launch failed" : tab->start_error());
            self->staged_panes_.emplace_back(std::move(tab), std::move(directory));
            return self->reopen_pane(reopening);
        }
        if (!ok) self->launch_error(diagnostic(tab->start_error()));
        else {
            if (shell) self->shell_dirs_[tab.get()].launch_shell = directory.launch_shell;
            self->attach_tab(std::move(tab), shell || self->workspace_.isolated);
        }
        if (self->close_after_spawn_) {
            self->close_after_spawn_ = false;
            self->close_window();
        }
    }, approved);
}

void TerminalTabs::attach_tab(Tab tab, bool shell, bool background, int split_index) {
    // Install once. The widget owns both its PTY watchers and these actions;
    // look up the current parent at dispatch rather than retaining a window.
    auto owner = [view = tab.get()] { return dynamic_cast<TerminalTabs *>(view->parent()); };
    tab->bell.connect([owner, view = tab.get()] {
        auto *self = owner();
        if (!self || self->closing_window_ || view->closing() || self->viewing(view)) return;
        if (!self->unread_bells_.insert(view).second) return;
        if (view->is_visible()) self->update();
        else self->update(self->tab_bar_rect_);
        if (self->sessions_->is_visible()) self->refresh_sessions();
        self->sync_attention();
    });
    tab->error.connect([](int code) { std::fprintf(stderr, "szponterm: terminal error %d\n", code); });
    tab->start_failed.connect([owner, view = tab.get()](const std::string &message) {
        if (auto *self = owner(); self && self->pending_.get() != view) self->launch_error(diagnostic(message));
    });
    tab->title_changed.connect([owner](const std::string &) {
        if (auto *self = owner()) self->sync_window_title();
    });
    tab->metrics_changed.connect([owner] { if (auto *self = owner()) self->update_hints(); });
    tab->process_exited.connect([owner, view = tab.get()](int) {
        auto *self = owner();
        if (!self) return;
        self->restore_ended(view);
        if (self->dragged_.lock().get() == view) self->cancel_drag();
        if (view->closing()) return self->remove_tab(view);
        if (self->reviewed_tab_.lock().get() == view) self->dialog_->dismiss();
        self->sync_window_title();
        // A naturally exited shell has no further PTY events. Keep its
        // scrollback available while deciding an outstanding profile save.
        if (self->tabs_.size() == 1 && self->tabs_.front().panes.size() == 1 && self->shell_dirs_.count(view) && self->defer_exit_ &&
            !self->waiting_preferences_ && !self->closing_window_ && !self->pending_ &&
            !self->write_ && !self->dialog_->is_visible() && self->restore_dirs_.empty()) {
            self->waiting_preferences_ = self->defer_exit_([self, view] {
                if (self->tabs_.size() == 1 && self->tabs_.front().panes.size() == 1 && self->current().get() == view) self->close_window();
            });
        }
    });
    tab->shortcut.connect([owner](KeyEvent &event, bool application) {
        if (auto *self = owner()) {
            self->sync_pane_focus();
            self->shortcut(event, application);
        }
    });
    // TerminalWidget stores immutable labels. Build the management menu on
    // demand so an existing PTY always uses the current account language.
    tab->add_menu_action("SzponTerm …", [owner, weak = std::weak_ptr<TerminalWidget>(tab)] {
        if (auto *self = owner()) {
            self->sync_pane_focus();
            self->show_actions(weak.lock());
        }
    });
    adopt_tab(std::move(tab), shell, background, {}, split_index);
}

void TerminalTabs::show_actions(Tab tab) {
    if (!tab || tabs_.empty() || closing_window_ || dialog_->is_visible()) return;
    cancel_drag();
    hide_sessions();
    menu_job_.reset();
    auto action = [&](const char *label, auto invoke) {
        actions_.push_back({label, std::move(invoke)});
    };
    action("New Tab", [](TerminalTabs &t) { t.add_tab(); });
    action("Split Vertically  Ctrl+Alt+V", [](TerminalTabs &t) { t.split_pane(true); });
    action("Split Horizontally  Ctrl+Alt+H", [](TerminalTabs &t) { t.split_pane(false); });
    action("Next Pane  Ctrl+Alt+Right", [](TerminalTabs &t) { t.cycle_pane(1); });
    action("Move Pane…  Ctrl+Alt+M", [](TerminalTabs &t) { t.choose_pane_target(); });
    action("Close Pane  Ctrl+Shift+W", [](TerminalTabs &t) { t.request_close(t.current()); });
    action("Reopen Closed Tab  Ctrl+Shift+T", [](TerminalTabs &t) { t.reopen_tab(); });
    action("Closed Tab History…", [](TerminalTabs &t) { t.show_history(); });
    action("New Tab in Folder…  Ctrl+Shift+Y", [](TerminalTabs &t) { t.choose_directory(); });
    action("Open Pane Folder in Szponter  Ctrl+Alt+O", [weak = std::weak_ptr<TerminalWidget>(tab)](TerminalTabs &t) {
        t.browse_folders(FolderScope::Pane, weak.lock());
    });
    action("Open Folders of This Tab in Szponter", [](TerminalTabs &t) { t.browse_folders(FolderScope::ActiveTab); });
    action("Choose Session Folders…", [](TerminalTabs &t) { t.browse_folders(FolderScope::Selection); });
    action("Open Copied Locations in Tabs…", [](TerminalTabs &t) { t.choose_project(true); });
    action("Open Project Folders (.files0)…", [](TerminalTabs &t) { t.choose_project(false); });
    action("Resume document import…", [](TerminalTabs &t) { t.recover_documents(false); });
    if (document_report_) action(document_report_->editor ? "SzpontEdit launch report" : "Document launch report", [](TerminalTabs &t) {
        if (t.closing_window_ || t.dialog_->is_visible() || t.session_busy()) return;
        t.preview_ = t.document_report_;
        t.review_documents();
    });
    action("Retry Project Folders…", [](TerminalTabs &t) {
        if (t.closing_window_ || t.dialog_->is_visible() || t.session_busy()) return;
        if (!t.project_retry_) return t.session_notice(msg("No failed project folders to retry."));
        t.review_project(t.project_retry_);
    });
    action("Export Project Folders (.files0)…", [](TerminalTabs &t) { t.browse_folders(FolderScope::Project); });
    action("Retry Failed Tab…  Ctrl+Shift+R", [weak = std::weak_ptr<TerminalWidget>(tab)](TerminalTabs &t) {
        if (auto target = weak.lock()) t.retry_tab(target);
    });
    action("New Window  Ctrl+Shift+O", [](TerminalTabs &t) { t.new_window(WindowAction::NewShell); });
    action("Detach Tab  Ctrl+Shift+D", [](TerminalTabs &t) { t.new_window(WindowAction::DetachTab); });
    action("All Tabs  Ctrl+Shift+L", [](TerminalTabs &t) { t.toggle_sessions(); });
    action("Export Tabs and Panes…  Ctrl+Shift+U", [](TerminalTabs &t) { t.choose_transcript(); });
    action("Rename Tab  Ctrl+Shift+N", [weak = std::weak_ptr<TerminalWidget>(tab)](TerminalTabs &t) {
        if (auto target = weak.lock()) t.rename_tab(target);
    });
    if (!workspace_.isolated) {
        action("Session Sets  Ctrl+Shift+J", [](TerminalTabs &t) { t.manage_sets(); });
        action("Resume interrupted restore…", [](TerminalTabs &t) {
            if (t.closing_window_ || t.dialog_->is_visible() || t.session_busy()) return;
            auto job = std::make_shared<SessionWrite>();
            job->task = SessionWrite::Task::Restore;
            job->recovery_only = true;
            t.recover_restore(job);
        });
        action("Review Failed Merge…", [](TerminalTabs &t) { t.retry_merge(); });
        action("Open Last Session", [](TerminalTabs &t) { t.restore_session(); });
        action("Clear Last Session…", [](TerminalTabs &t) { t.clear_session(); });
    }
    action("Preferences", [](TerminalTabs &t) { t.open_preferences(); });
    layout_tabs(false);
    refresh_choices();
    sessions_->set_selected(0);
    sessions_->set_visible(true);
    sessions_->set_focus();
}

void TerminalTabs::choose_pane_target() {
    if (tabs_.empty() || closing_window_ || dialog_->is_visible() || current()->closing()) return;
    cancel_drag();
    hide_sessions();
    if (session_busy() || waiting_preferences_ || !checking_history_.empty() || current()->export_pending())
        return session_notice(msg("Finish the pending terminal operation before moving a pane."));

    if (tabs_[active_tab_].panes.size() > 1)
        pane_targets_.push_back({PaneAction::NewTab, {}, msg("Move to New Tab")});
    pane_targets_.push_back({PaneAction::NewWindow, {}, msg("Move to New Window")});
    // Only windows sharing the same ID pool can exchange live session records.
    auto list = [&](TerminalTabs &owner) {
        if (owner.set_ != set_ || owner.closing_window_ || owner.waiting_preferences_) return;
        for (size_t i = 0; i < owner.tabs_.size(); ++i) {
            const auto &group = owner.tabs_[i];
            if (group.contains(current().get()) || group.selected->closing()) continue;
            auto prefix = &owner == this ? msg("Tab ") : msg("Window ") + std::to_string(owner.window_order_ + 1) + msg(" · Tab ");
            auto label = prefix + std::to_string(i + 1) + ": " + owner.tab_caption(*group.selected);
            pane_targets_.push_back({PaneAction::Columns, group.selected, msg("Split Vertically · ") + label});
            pane_targets_.push_back({PaneAction::Rows, group.selected, msg("Split Horizontally · ") + label});
        }
    };
    list(*this);
    for (auto &[owner, window] : workspace_.windows) if (owner != this) list(*owner);
    layout_tabs(false);
    refresh_choices();
    sessions_->set_selected(0);
    sessions_->set_visible(true);
    sessions_->set_focus();
}

// Do not enumerate windows or rebind actions on a language change. A window
// can close while the menu is open; its row must never target a different PTY.
void TerminalTabs::refresh_choices() {
    std::vector<ListEntry> rows;
    for (const auto &action : actions_) rows.push_back({tr(action.message), {}, {}});
    for (const auto &target : pane_targets_) rows.push_back({target.label.text(), {}, {}});
    sessions_->set_entries(std::move(rows), sessions_->is_visible());
}

void TerminalTabs::move_pane(PaneTarget target) {
    hide_sessions();
    if (tabs_.empty() || closing_window_ || dialog_->is_visible()) return;
    if (partial_restore() && workspace_.restore) return session_notice(msg("Finish or abandon the restore before moving panes."));
    auto view = current();
    if (view->closing() || view->export_pending() || session_busy() || waiting_preferences_ ||
        merging_ || !checking_history_.empty()) return session_notice(msg("The terminal is busy. Try again."));
    if (target.action == PaneAction::NewWindow) return new_window(WindowAction::DetachPane);

    TerminalTabs *dest = this;
    int index = -1;
    PaneSlot slot;
    if (target.action == PaneAction::NewTab) {
        if (tabs_[active_tab_].panes.size() == 1) return;
    } else {
        // Resolve the selected leaf again: another window may have reordered,
        // closed or moved its tabs while the picker was open.
        auto anchor = target.anchor.lock();
        dest = anchor ? dynamic_cast<TerminalTabs *>(anchor->parent()) : nullptr;
        if (!dest || dest->set_ != set_ || dest->closing_window_ || dest->waiting_preferences_ ||
            dest->merging_ || !dest->checking_history_.empty() || anchor->closing() ||
            tabs_[active_tab_].contains(anchor.get())) return session_notice(msg("The destination is no longer available."));
        auto group = std::find_if(dest->tabs_.begin(), dest->tabs_.end(),
                                  [&](const auto &tab) { return tab.selected == anchor; });
        if (group == dest->tabs_.end()) return session_notice(msg("The destination pane changed. Choose it again."));
        index = int(group - dest->tabs_.begin());
        auto pane = std::find_if(group->panes.begin(), group->panes.end(), [&](const Pane &p) { return p.view == anchor; });
        if (pane == group->panes.end()) return session_notice(msg("The destination pane is no longer available."));
        if (pane->slot.path.size() >= 2 * max_depth || (dest != this && dest->all_panes().size() >= max_tabs))
            return session_notice(msg("Pane limit reached."));
        bool columns = target.action == PaneAction::Columns;
        if ((columns ? anchor->width() : anchor->height()) < ui_px(columns ? 240 : 120))
            return session_notice(msg("Enlarge the destination before splitting this pane."));
        if (dest != this) dest->hide_sessions();
        slot = split_slot(pane->slot, columns);
    }

    if (dest == this) {
        // Keep the child and all its metadata attached; only change the tree.
        if (unlink_pane(active_tab_, view.get()) && active_tab_ < index) --index;
    } else {
        transfer_view(view, *dest);
    }
    dest->adopt_tab(view, dest->shell_dirs_.count(view.get()), false, slot, index);
    if (dest == this) return;

    auto &backend = X11Backend::instance();
    auto *data = static_cast<X11WindowData *>(dest->window_.backend_handle());
    if (auto *display = backend.display(); display && data && data->x_win) {
        XEvent event{};
        auto &msg = event.xclient;
        msg.type = ClientMessage;
        msg.display = display;
        msg.window = data->x_win;
        msg.message_type = XInternAtom(display, "_NET_ACTIVE_WINDOW", False);
        msg.format = 32;
        msg.data.l[0] = 1;
        XSendEvent(display, backend.root_window(), False, SubstructureRedirectMask | SubstructureNotifyMask, &event);
        XFlush(display);
    }
}

void TerminalTabs::transfer_view(const Tab &view, TerminalTabs &dest) {
    view->cancel_paste();
    dest.shell_dirs_.insert(shell_dirs_.extract(view.get()));
    dest.retry_options_.insert(retry_options_.extract(view.get()));
    dest.names_.insert(names_.extract(view.get()));
    dest.unread_bells_.insert(unread_bells_.extract(view.get()));
    remove_tab(view.get());
}

void TerminalTabs::new_window(WindowAction action) {
    if (closing_window_ || waiting_preferences_ || dialog_->is_visible() || write_ || pending_ ||
        !restore_dirs_.empty() || !reopening_.empty() || tabs_.empty()) return;
    if (action != WindowAction::NewShell && partial_restore() && workspace_.restore)
        return session_notice(msg("Finish or abandon the restore before detaching panes."));
    auto tab = current();
    auto group = action == WindowAction::DetachPane ? TerminalTab{{{tab, {}}}, tab} : tabs_[active_tab_];
    for (const auto &pane : group.panes)
        if (pane.view->closing() || (action != WindowAction::NewShell &&
            (pane.view->export_pending() || checking_history_.count(pane.view.get())))) return;
    cancel_drag();
    hide_sessions();
    auto *dest = workspace_.create();
    if (!dest) return launch_error(msg("Cannot create a terminal window."));
    dest->set_ = set_;
    if (action == WindowAction::NewShell) return dest->start_tab({}, {}, {tab->working_directory()});

    for (const auto &[view, slot] : group.panes) {
        transfer_view(view, *dest);
        dest->adopt_tab(view, dest->shell_dirs_.count(view.get()), true, slot);
    }
    dest->tabs_.front().select(tab);
    dest->switch_tab(0);
    auto remaining = all_panes();
    if (std::all_of(remaining.begin(), remaining.end(), [](const Tab &t) { return t->closing(); }))
        closing_window_ = true;
}

void TerminalTabs::adopt_tab(Tab tab, bool shell, bool background, std::optional<PaneSlot> detached, int split_index) {
    PaneSlot slot = detached.value_or(shell ? shell_dirs_[tab.get()].slot : PaneSlot{});
    if (shell) {
        auto &dir = shell_dirs_[tab.get()];
        if (!window_id_) window_id_ = ids().allocate_id();
        if (!dir.id) dir.id = ids().allocate_id();
        remember_directory(tab);
        // After child exit /proc no longer supplies a cwd. Sample only the
        // visible panes and refresh all surviving shells at close review.
        if (!directory_timer_) directory_timer_ = Application::instance()->set_interval(1000, [weak = weak_from_this()] {
            auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
            if (self && !self->workspace_.isolated && !self->workspace_.checked_documents &&
                !self->tabs_.empty() && !self->sessions_->is_visible()) self->recover_documents(true);
            if (self && !self->closing_window_ && !self->tabs_.empty())
                for (const auto &pane : self->tabs_[self->active_tab_].panes) self->remember_directory(pane.view);
            if (self && self->closed_tabs_ && self->sessions_->is_visible() && !self->workspace_.history->timer) {
                self->read_closed(HistoryEdit::Check, [](TerminalTabs &owner, HistoryOperation &job) {
                    if (owner.closed_tabs_ && (!job.success || !same_version(job.version, owner.history_version_)))
                        owner.hide_sessions();
                });
            }
        });
    }
    if (background) tab->set_visible(false);
    if (tab->parent() != this) {
        add_child(tab);
        add_child(sessions_);
        add_child(dialog_); // Keep the modal panel above every terminal.
    }
    int index = int(tabs_.size());
    if (slot.first() || tabs_.empty() || (merging_ && merge_new_tab_)) {
        tabs_.push_back({{{tab, slot}}, tab});
        if (merging_) merge_new_tab_ = false;
    } else if (split_index < 0 && (detached || !restore_dirs_.empty() || !staged_panes_.empty())) {
        --index;
        auto &group = tabs_.back();
        group.panes.push_back({tab, slot});
        if (background && !detached && index == active_tab_) {
            tab->set_visible(true);
            group.select(group.selected); // Preserve focus if the user opened a merging tab.
        } else if (slot.focused) group.select(tab);
    } else {
        index = split_index < 0 ? active_tab_ : split_index;
        auto &group = tabs_[index];
        auto pos = std::find_if(group.panes.begin(), group.panes.end(), [&](auto &p) { return p.view == group.selected; });
        group.panes.insert(pos + 1, {tab, slot});
        group.select(tab);
    }
    if (background) {
        arrange(bounds());
        if (sessions_->is_visible() && !menu_job_ && !closed_tabs_) refresh_sessions();
        update();
        return;
    }
    switch_tab(index);
}

void TerminalTabs::retire(int status) {
    if (retired_) return;
    if (auto op = restore_operation_.lock(); op && op == workspace_.restore) {
        for (auto &w : op->log.windows) if (w.id == restore_window_) w.state = WindowState::Closed;
        if (!op->checkpoint()) std::fprintf(stderr, "szponterm: cannot checkpoint closed window\n");
    }
    retired_ = closing_window_ = true;
    exit_status_ = status;
    if (workspace_.history && workspace_.history->timer) {
        waiting_history_ = true;
        workspace_.history->notified = false;
        return;
    }
    finish_retire();
}

void TerminalTabs::finish_retire() {
    waiting_history_ = false;
    // Detach and failed launches can leave no tab to review. Supersede
    // any earlier continuation that still refers to a removed tab.
    if (defer_exit_ && defer_exit_([this] { finish_retire(); })) {
        waiting_preferences_ = true;
        return;
    }
    workspace_.retire(this, exit_status_);
}

void TerminalTabs::close_window() {
    if (tabs_.empty() && (pending_ || write_ || !restore_dirs_.empty())) {
        close_after_spawn_ = true;
        return;
    }
    if (tabs_.empty()) {
        retire(1);
        return;
    }
    request_close(nullptr);
}

bool TerminalTabs::paste_paths(const std::vector<std::string> &paths) {
    if (closing_window_ || tabs_.empty() || dialog_->is_visible()) return false;
    sync_pane_focus();
    auto tab = current();
    return tab->paste_paths(paths);
}

void TerminalTabs::request_close(Tab target, const Review &approved, bool committed,
                                 std::optional<uint64_t> close_generation, bool entire_tab) {
    if (closing_window_ || waiting_preferences_ || dialog_->is_visible() || write_) return;
    if (target && (target == pending_ || target->closing() || checking_history_.count(target.get()))) return;
    if (target && !restore_dirs_.empty()) return;
    sync_pane_focus();
    auto panes = all_panes();
    auto group = std::find_if(tabs_.begin(), tabs_.end(), [&](auto &t) { return t.contains(target.get()); });
    if (target && group == tabs_.end()) return;
    bool multiple = target && group->panes.size() > 1;
    if (entire_tab && target && pending_ && group->contains(pending_.get())) return;
    auto included = [&](const Tab &t) { return !target || t == target || (entire_tab && group->contains(t.get())); };
    bool whole_window = !target || std::all_of(panes.begin(), panes.end(), [&](const Tab &t) {
        return included(t) || t->closing();
    });
    if (whole_window && failed_project_) return recover_project();
    if (whole_window && (pending_ || !restore_dirs_.empty() || !reopening_.empty())) {
        if (!target) close_after_spawn_ = true;
        // Do not remove the last live tab while its replacement is starting.
        return;
    }
    cancel_drag();
    hide_sessions();
    // A picker, an outstanding overwrite decision or a worker still owns
    // the export. Reveal its tab instead of cancelling it during teardown.
    for (size_t i = 0; i < tabs_.size(); ++i) {
        for (auto &pane : tabs_[i].panes) if (included(pane.view) && pane.view->export_pending()) {
            tabs_[i].select(pane.view);
            switch_tab(static_cast<int>(i));
            return;
        }
    }
    Review current;
    std::vector<Tab> sessions;
    bool confirm = false;
    for (auto &tab : panes) {
        if (!included(tab) || tab->closing()) continue;
        tab->cancel_paste();
        auto state = tab->activity();
        if (state.at_risk() && std::find(approved.begin(), approved.end(), state) == approved.end()) confirm = true;
        sessions.push_back(tab);
        current.push_back(std::move(state));
    }
    if (confirm) {
        reviewed_tab_ = target;
        if (auto *focus = window_.focused_widget()) previous_focus_ = focus->weak_from_this();
        else previous_focus_.reset();
        bool single_pane = multiple && !entire_tab;
        auto title = single_pane ? msg("Close this pane?") : target ? msg("Close this tab?") : msg("Close all terminal tabs?");
        dialog_->present(title, msg("Commands may still be running.\nClosing can lose unsaved work."),
            single_pane ? msg("Close Pane") : target ? msg("Close Tab") : msg("Close All"),
            [this, single = bool(target), weak = reviewed_tab_, review = std::move(current), committed, close_generation, entire_tab] {
                auto tab = weak.lock();
                if (single && (!tab || tab->parent() != this)) return;
                request_close(tab, review, committed, close_generation, entire_tab);
            });
        return;
    }
    // Only an explicit tab close enters history, including the last tab.
    // Carry its generation through session publication and PTY teardown so
    // a concurrent clear or disable wins even over a delayed completion.
    if (target && (entire_tab || !multiple) && !committed && !close_generation && shell_dirs_.count(target.get())) {
        checking_history_.insert(target.get());
        read_closed(HistoryEdit::Capture, [target, entire_tab, review = std::move(current)](TerminalTabs &self, HistoryOperation &job) {
            self.checking_history_.erase(target.get());
            if (target->parent() != &self || target->closing() || self.dialog_->is_visible() || self.write_) return;
            if (job.success) return self.request_close(target, review, false,
                job.snapshot.enabled ? job.snapshot.generation : 0, entire_tab);
            self.dialog_->present(msg("Cannot read closed tab history"), msg("Retry or close this tab without saving its layout."),
                msg("Retry"), [&self, target, review, entire_tab] {
                    if (target->parent() == &self) self.request_close(target, review, false, {}, entire_tab);
                }, msg("Skip history"), [&self, target, review, entire_tab] {
                    if (target->parent() == &self) self.request_close(target, review, false, 0, entire_tab);
                });
        });
        return;
    }
    // Commit only after every live session has passed the same review.
    if (whole_window && !sessions.empty()) {
        // Gate PTY shutdown, not just destruction of the empty window. On
        // resume, recheck activity and ownership before using the review.
        if (defer_exit_ && defer_exit_([this, target, sessions, current, committed, close_generation, entire_tab] {
                // A tab opened during the decision wasn't part of this close.
                for (const auto &tab : all_panes())
                    if (!tab->closing() && std::find(sessions.begin(), sessions.end(), tab) == sessions.end()) return;
                if (!target || target->parent() == this) request_close(target, current, committed, close_generation, entire_tab);
            })) {
            waiting_preferences_ = true;
            return;
        }
        // Re-enter this review after publication: foreground jobs may have
        // changed while the worker or a conflict dialog held the snapshot.
        if (!committed && begin_session_commit(current, close_generation.value_or(0))) return;
        closing_window_ = true;
        if (prefs_win_) prefs_win_->hide();
        set_window_attention(false);
        pending_.reset();
    }
    if (close_generation.value_or(0) && !sessions.empty()) {
        // Session publication resumes a last-tab close with a null target.
        auto owner = std::find_if(tabs_.begin(), tabs_.end(), [&](const auto &t) { return t.contains(sessions.front().get()); });
        auto item = std::make_shared<HistoryOperation>(HistoryEdit::Add, *close_generation);
        auto &entry = item->entry;
        entry.generation = *close_generation;
        entry.position = std::count_if(tabs_.begin(), owner, [](const auto &tab) { return !tab.selected->closing(); });
        for (const auto &[view, slot] : owner->panes) {
            if (view->closing()) continue;
            remember_directory(view);
            auto found = shell_dirs_.find(view.get());
            if (found == shell_dirs_.end() || found->second.failed) break;
            const auto &dir = found->second;
            if (!dir.identity.filesystem || !dir.identity.generation || dir.path.empty() || dir.path.front() != '/' ||
                dir.path.size() > max_directory || dir.path.find('\0') != std::string::npos) break;
            auto name = names_.find(view.get());
            entry.panes.push_back({dir.path, dir.identity, name == names_.end() ? std::string{} : name->second, slot});
        }
        if (entry.panes.size() != owner->panes.size()) {
            std::vector<PaneSlot *> kept;
            for (auto &pane : entry.panes) kept.push_back(&pane.slot);
            prune_slots(kept);
        }
        size_t consumed = 0;
        if (entry.panes.size() == sessions.size() && sessions.size() <= max_tabs && size_t(entry.position) < max_tabs &&
            valid_tab_slots(entry.panes, consumed) && consumed == sessions.size()) {
            // Reserve one FIFO entry before even an already-reaped pane is removed.
            item->ready = false;
            item->remaining = sessions.size();
            for (const auto &view : sessions) closing_history_[view.get()] = item;
            queue_history(std::move(item));
        }
    }
    for (size_t i = 0; i < sessions.size(); ++i) {
        // A reaped child will never send another process_exited signal.
        auto shell = shell_dirs_.find(sessions[i].get());
        if (sessions[i]->finished() || (shell != shell_dirs_.end() && shell->second.failed))
            remove_tab(sessions[i].get());
        else sessions[i]->request_close(std::move(current[i]));
    }
    sync_window_title();
}

void TerminalTabs::remove_tab(TerminalWidget *view) {
    auto it = std::find_if(tabs_.begin(), tabs_.end(), [view](const auto &t) { return t.contains(view); });
    if (it == tabs_.end()) return;
    int index = static_cast<int>(it - tabs_.begin());
    cancel_drag();
    bool dismiss = reviewed_tab_.lock().get() == view || editing_.lock().get() == view;
    auto shell = shell_dirs_.find(view);
    restore_ended(view);
    if (auto item = closing_history_.extract(view)) {
        auto &operation = *item.mapped();
        if (--operation.remaining == 0) operation.ready = true;
    }
    names_.erase(view);
    retry_options_.erase(view);
    if (set_ && shell != shell_dirs_.end() && shell->second.failed) set_->incomplete = true;
    shell_dirs_.erase(view);
    unread_bells_.erase(view);
    remove_child(view->shared_from_this());
    bool removed = unlink_pane(index, view);
    if (tabs_.empty()) {
        set_window_attention(false);
        if (launching_ || preview_ || scanning_ || project_launch_ || project_review_) return;
        pending_.reset();
        retire(0);
        dialog_->dismiss();
        return;
    }
    switch_tab(active_tab_ - (removed && index < active_tab_));
    if (dismiss) dialog_->dismiss();
}

bool TerminalTabs::unlink_pane(int index, TerminalWidget *view) {
    auto &group = tabs_[index];
    auto pane = std::find_if(group.panes.begin(), group.panes.end(), [view](auto &p) { return p.view.get() == view; });
    size_t preferred = pane - group.panes.begin();
    group.panes.erase(pane);
    tab_hits_.clear();
    if (!group.panes.empty()) {
        group.collapse(preferred);
        return false;
    }
    tabs_.erase(tabs_.begin() + index);
    if (index < first_tab_) --first_tab_;
    return true;
}

void TerminalTabs::switch_tab(int index) {
    cancel_drag();
    actions_.clear();
    pane_targets_.clear();
    transcript_.reset();
    closed_tabs_.reset();
    sessions_->set_visible(false);
    active_tab_ = std::clamp(index, 0, static_cast<int>(tabs_.size()) - 1);
    for (size_t i = 0; i < tabs_.size(); ++i) {
        bool active = static_cast<int>(i) == active_tab_;
        for (auto &pane : tabs_[i].panes) {
            if (!active && pane.view->is_visible()) {
                remember_directory(pane.view);
                pane.view->cancel_paste();
            }
            pane.view->set_visible(active);
        }
    }
    arrange(bounds());
    if (!dialog_->is_visible()) {
        if (closing_window_ || current()->closing()) window_.set_focused_widget(nullptr);
        else current()->restore_input_focus();
    }
    sync_attention();
    sync_window_title();
    update();
}

void TerminalTabs::shortcut(KeyEvent &event, bool application) {
    if (tabs_.empty() || dialog_->is_visible() || closing_window_) return;
    const auto sym = event.keysym();
    const auto mods = event.modifiers();
    if (sym == XK_Escape && !dragged_.expired()) cancel_drag();
    else if (mods.ctrl && mods.alt && !mods.shift) {
        if (sym == XK_v || sym == XK_V) split_pane(true);
        else if (sym == XK_h || sym == XK_H) split_pane(false);
        else if (sym == XK_m || sym == XK_M) choose_pane_target();
        else if (sym == XK_o || sym == XK_O) browse_folders(FolderScope::Pane, current());
        else if (sym == XK_Right || sym == XK_Left) cycle_pane(sym == XK_Right ? 1 : -1);
        else return;
    } else if (mods.ctrl && mods.shift) {
        if (sym == XK_T || sym == XK_t) reopen_tab();
        else if (sym == XK_Y || sym == XK_y) choose_directory();
        else if (sym == XK_O || sym == XK_o) new_window(WindowAction::NewShell);
        else if (sym == XK_D || sym == XK_d) new_window(WindowAction::DetachTab);
        else if (sym == XK_N || sym == XK_n) rename_tab(current());
        else if (sym == XK_R || sym == XK_r) {
            auto shell = shell_dirs_.find(current().get());
            if (shell == shell_dirs_.end() || !shell->second.failed) return;
            retry_tab(current());
        }
        else if (sym == XK_Page_Up) move_active(active_tab_ - 1);
        else if (sym == XK_Page_Down) move_active(active_tab_ + 1);
        else if (sym == XK_L || sym == XK_l) toggle_sessions();
        else if (sym == XK_U || sym == XK_u) choose_transcript();
        else if ((sym == XK_J || sym == XK_j) && !workspace_.isolated) manage_sets();
        else if (sym == XK_W || sym == XK_w) request_close(current());
        else if (sym == XK_P || sym == XK_p) open_preferences();
        else if (sym == XK_Tab || sym == XK_ISO_Left_Tab)
            switch_tab((active_tab_ + tabs_.size() - 1) % tabs_.size());
        else return;
    } else if (mods.ctrl && sym == XK_Tab) {
        switch_tab((active_tab_ + 1) % tabs_.size());
    } else if (!application && mods.alt && sym >= XK_1 && sym <= XK_9) {
        if (sym - XK_1 < tabs_.size()) switch_tab(sym - XK_1);
    } else return;
    event.accept();
}

void TerminalTabs::language_changed() {
    if (refresh_preferences_) refresh_preferences_();
    dialog_->refresh_labels();
    if (retired_) return;
    name_input_->set_placeholder(input_hint_.text());
    if (!tabs_.empty()) sync_window_title();
    for (auto &pane : all_panes()) {
        auto options = retry_options_.find(pane.get());
        auto dir = shell_dirs_.find(pane.get());
        if (options == retry_options_.end() || dir == shell_dirs_.end()) continue;
        if (pane == pending_) pane->set_start_notice(tr("Starting terminal…"));
        else if (!options->second.error.empty())
            pane->set_start_notice(tr("Ctrl+Shift+R: Retry  ·  ") + reason_text(options->second.error) + ": " + dir->second.path);
    }
    if (sessions_->is_visible()) {
        int selected = sessions_->selected();
        int first = sessions_->first_visible();
        if (!actions_.empty() || !pane_targets_.empty()) refresh_choices();
        else if (menu_job_) show_sets(menu_job_);
        else if (closed_tabs_) display_history(*closed_tabs_, selected);
        else if (transcript_) show_transcript(selected);
        else if (!folder_sources_.empty()) show_folders(selected);
        else refresh_sessions();
        sessions_->set_selected(selected);
        sessions_->restore_view(first);
    }
    if (repairs_->is_visible()) {
        int selected = repairs_->selected();
        int first = repairs_->first_visible();
        if (project_review_) review_project(project_review_, selected);
        else if (preview_) review_documents(selected);
        else if (repair_job_ && repair_job_->reviewing_restore) {
            review_restore(repair_job_);
            repairs_->set_selected(selected);
        }
        else if (repair_job_) review_directories(repair_job_, selected);
        repairs_->restore_view(first);
    }
    layout_tabs(true);
    update();
}

void TerminalTabs::toggle_sessions() {
    cancel_drag();
    if (sessions_->is_visible()) return hide_sessions();
    if (tabs_.empty() || dialog_->is_visible() || closing_window_) return;
    menu_job_.reset();
    layout_tabs(false);
    refresh_sessions();
    sessions_->set_selected(active_tab_);
    sessions_->set_visible(true);
    sessions_->set_focus();
}

void TerminalTabs::refresh_sessions() {
    if (!actions_.empty() || menu_job_ || closed_tabs_ || transcript_ || !pane_targets_.empty() || !folder_sources_.empty()) return;
    std::vector<ListEntry> entries;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        std::string label = std::to_string(i + 1) + ". " + tab_caption(*tabs_[i].selected).text();
        if (tabs_[i].panes.size() > 1) label += " · " + std::to_string(tabs_[i].panes.size()) + tr(" panes");
        if (has_bell(tabs_[i].selected)) label.insert(0, "! ");
        entries.push_back({std::move(label), {}, {}});
    }
    entries.push_back({tr("Reopen Closed Tab  Ctrl+Shift+T"), {}, {}});
    entries.push_back({tr("Closed Tab History…"), {}, {}});
    entries.push_back({tr("Open files0…"), {}, {}});
    entries.push_back({tr("Open positions0…"), {}, {}});
    entries.push_back({tr("Open copied locations in tabs…"), {}, {}});
    entries.push_back({tr("Open project folders (.files0)…"), {}, {}});
    entries.push_back({tr("Window and tab actions…"), {}, {}});
    sessions_->set_entries(std::move(entries), sessions_->is_visible());
}

void TerminalTabs::hide_sessions() {
    actions_.clear();
    folder_sources_.clear();
    pane_targets_.clear();
    transcript_.reset();
    closed_tabs_.reset();
    if (!sessions_->is_visible()) return;
    sessions_->set_visible(false);
    if (!tabs_.empty() && !current()->closing()) current()->restore_input_focus();
    else window_.set_focused_widget(nullptr);
}

void TerminalTabs::on_key_down(KeyEvent &event) {
    if (!sessions_->is_visible()) return;
    if (event.keysym() == XK_Escape) {
        bool cancelled = bool(transcript_);
        hide_sessions();
        if (cancelled && !tabs_.empty()) current()->notify_transcript_cancelled();
        event.accept();
    } else shortcut(event, false);
}

void TerminalTabs::layout_tabs(bool reveal_active) {
    // A PTY can disappear between two pointer events. Never close its
    // replacement at the same coordinates before the new strip is drawn.
    tabs_painted_ = false;
    tab_hits_.clear();
    const int count = static_cast<int>(tabs_.size());
    const int row = ThemeManager::instance().control_height() + ui_px(4);
    const int top = tab_bar_rect_.bottom();
    const int items = !actions_.empty() ? int(actions_.size()) : !folder_sources_.empty() ? int(folder_sources_.size()) + 1 :
                      !pane_targets_.empty() ? int(pane_targets_.size()) : transcript_ ? transcript_->rows() :
                      closed_tabs_ ? int(closed_tabs_->entries.size()) + (closed_tabs_->entries.empty() ? 1 : 4) + int(closed_tabs_->enabled) :
                      !menu_job_ ? count + 7 : menu_job_->menu_rows();
    const int rows = std::min({items, 12, std::max(1, (height() - top) / row)});
    const int menu_w = std::min(width(), ui_px(closed_tabs_ || transcript_ || (menu_job_ && menu_job_->browsing_versions) ||
                                               !actions_.empty() || !pane_targets_.empty() || !folder_sources_.empty() ? 620 : 340));
    sessions_->arrange({width() - menu_w, top, menu_w, std::min(height() - top, rows * row)});
    if (!count || tab_bar_rect_.is_empty()) return;

    const int pad = ui_px(6);
    const int gap = ui_px(4);
    const int min_tab = ui_px(88);
    const int btn_h = ui_px(24);
    const int btn_y = (tab_bar_rect_.height - btn_h) / 2;

    // Reserve the session picker and a tab before fitting optional tools.
    int rx = width() - pad;
    auto place_right = [&](int w, int reserve) -> Rect {
        if (rx - w - gap < pad + reserve) return {};
        rx -= w;
        Rect r{rx, btn_y, w, btn_h};
        rx -= gap;
        return r;
    };
    const bool polish = polish_messages();
    int picker_width = ui_px(polish ? 52 : 38);
    sessions_btn_ = {std::max(0, rx - picker_width), btn_y, std::min(width(), picker_width), btn_h};
    rx = sessions_btn_.x - gap;
    // Keep room for either two tabs or a compact tab with both arrows.
    int reserve = min_tab;
    if (count == 2) reserve = std::min(rx - pad, 2 * min_tab + gap);
    if (count > 2) reserve = ui_px(64) + 2 * (btn_h + gap);
    new_tab_btn_ = place_right(ui_px(28), reserve);
    prefs_btn_ = place_right(ui_px(polish ? 58 : 46), reserve);
    find_btn_ = place_right(ui_px(polish ? 56 : 42), reserve);
    zoom_in_btn_ = place_right(ui_px(28), reserve + ui_px(28) + gap);
    zoom_out_btn_ = zoom_in_btn_.is_empty() ? Rect{} : place_right(ui_px(28), reserve);
    clear_btn_ = place_right(ui_px(polish ? 66 : 44), reserve);
    prev_btn_ = next_btn_ = {};
    if (count > (rx - pad + gap) / (min_tab + gap) && rx - pad >= ui_px(64) + 2 * (btn_h + gap)) {
        next_btn_ = place_right(btn_h, ui_px(64) + btn_h + gap);
        prev_btn_ = place_right(btn_h, ui_px(64));
    }
    const int available = rx - pad;
    const int visible = std::clamp((available + gap) / (min_tab + gap), 1, count);
    if (reveal_active) first_tab_ = std::clamp(first_tab_, active_tab_ - visible + 1, active_tab_);
    first_tab_ = std::clamp(first_tab_, 0, count - visible);
    const int w = std::min(ui_px(184), (available - (visible - 1) * gap) / visible);
    if (w < ui_px(24)) return;
    for (int i = 0; i < visible; ++i) {
        Rect box{pad + i * (w + gap), gap, w, top - gap};
        Rect close;
        if (w >= ui_px(60)) {
            int size = ui_px(16);
            close = {box.right() - size - pad, box.y + (box.height - size) / 2, size, size};
        }
        tab_hits_.push_back({tabs_[first_tab_ + i].selected, box, close});
    }
}

void TerminalTabs::scroll_tabs(int delta) {
    first_tab_ += delta;
    layout_tabs(false);
    update(tab_bar_rect_);
}

void TerminalTabs::move_active(int destination) {
    cancel_drag();
    hide_sessions();
    if (tabs_.empty() || current()->closing() || !restore_dirs_.empty()) return;
    destination = std::clamp(destination, 0, static_cast<int>(tabs_.size()) - 1);
    // Only change strip order. The focused widget and its PTY stay attached.
    auto from = tabs_.begin() + active_tab_;
    auto to = tabs_.begin() + destination;
    if (from < to) std::rotate(from, from + 1, to + 1);
    else if (from > to) std::rotate(to, from, from + 1);
    active_tab_ = destination;
    layout_tabs(true);
    sync_window_title();
}

void TerminalTabs::cancel_drag() {
    resizing_.reset();
    dragged_.reset();
    if (!drag_timer_) return;
    Application::instance()->cancel_timer(drag_timer_);
    drag_timer_ = 0;
    layout_tabs(true);
    update(tab_bar_rect_);
}

// Boundary in the current visible strip, before removing the source tab.
int TerminalTabs::insertion_slot() const {
    if (!drag_timer_ || tab_hits_.empty() || !tab_bar_rect_.contains(drag_pos_) ||
        drag_pos_.x > tab_hits_.back().box.right() + ui_px(4)) return -1;
    int slot = 0;
    for (const auto &hit : tab_hits_) {
        if (drag_pos_.x < hit.box.x + hit.box.width / 2) break;
        ++slot;
    }
    return slot;
}

void TerminalTabs::drag_scroll() {
    if (!drag_timer_ || tab_hits_.empty()) return;
    if (dragged_.expired() || closing_window_ || dialog_->is_visible() || !window_.is_focused())
        return cancel_drag();
    if (insertion_slot() < 0) return;
    const int edge = std::min(ui_px(18), tab_hits_.front().box.width / 3);
    if (drag_pos_.x <= tab_hits_.front().box.x + edge && first_tab_ > 0) scroll_tabs(-1);
    else if (drag_pos_.x >= tab_hits_.back().box.right() - edge &&
             first_tab_ + tab_hits_.size() < tabs_.size()) scroll_tabs(1);
}

void TerminalTabs::on_mouse_move(MouseEvent &event) {
    if (resizing_) {
        const auto &bar = *resizing_;
        int offset = bar.columns ? event.pos().x - bar.area.x : event.pos().y - bar.area.y;
        int extent = bar.columns ? bar.area.width : bar.area.height;
        int ratio = std::clamp(offset * 100 / std::max(1, extent), 10, 90);
        size_t d = bar.prefix.size();
        for (auto &pane : tabs_[active_tab_].panes) {
            auto &path = pane.slot.path;
            if (path.size() > d + 1 && !path.compare(0, d, bar.prefix)) path[d + 1] = char(ratio);
        }
        arrange_panes();
        update();
        event.accept();
        return;
    }
    if (dragged_.expired()) return;
    if (!drag_timer_) {
        if (std::abs(event.pos().x - drag_pos_.x) < ui_px(5)) return;
        drag_timer_ = Application::instance()->set_interval(180, [weak = weak_from_this()] {
            if (auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock())) self->drag_scroll();
        });
    }
    drag_pos_ = event.pos();
    update(tab_bar_rect_);
    event.accept();
}

void TerminalTabs::on_mouse_up(MouseEvent &event) {
    if (resizing_) {
        resizing_.reset();
        event.accept();
        return;
    }
    auto source = dragged_.lock();
    if (!source) return;
    drag_pos_ = event.pos();
    int slot = insertion_slot();
    if (event.button() != MouseButton::Left || slot < 0 || source->closing() ||
        closing_window_ || dialog_->is_visible() || tabs_.empty() || current() != source)
        return cancel_drag();
    int boundary = first_tab_ + slot;
    move_active(boundary - (boundary > active_tab_));
    event.accept();
}

void TerminalTabs::on_paint(Painter &painter) {
    if (tabs_.empty()) return;
    sync_pane_focus();
    auto pal = current()->current_palette();
    if (tabs_[active_tab_].panes.size() > 1) {
        painter.fill_rect({0, tab_bar_rect_.height, width(), height() - tab_bar_rect_.height}, pal.chrome_border);
        for (const auto &pane : tabs_[active_tab_].panes) {
            auto box = pane.view->bounds();
            if (pane.view == current() || unread_bells_.count(pane.view.get()))
                painter.draw_rect({box.x - 2, box.y - 2, box.width + 4, box.height + 4}, pal.accent,
                                  pane.view == current() ? 2 : 1);
        }
    }
    if (!tab_bar_visible()) return;
    auto &theme = current_theme();
    painter.fill_rect(tab_bar_rect_, pal.chrome_bg);
    painter.fill_rect({0, tab_bar_rect_.bottom() - 1, width(), 1}, pal.chrome_border);

    auto draw_util = [&](const Rect &r, const std::string &label, bool highlight = false) {
        if (r.is_empty()) return;
        painter.fill_rounded_rect(r, ui_px(6), highlight ? pal.accent.with_opacity(0.2f) : theme.control_bg());
        painter.draw_rounded_rect(r, ui_px(6), highlight ? pal.accent : theme.control_border(), 1);
        painter.draw_text(r, label, theme.caption_font(), highlight ? pal.accent : theme.text_primary(),
                          TextAlignment::Center, VerticalAlignment::Center);
    };
    draw_util(prev_btn_, "<", first_tab_ > 0);
    draw_util(next_btn_, ">", first_tab_ + tab_hits_.size() < tabs_.size());
    draw_util(sessions_btn_, tr("Tabs"), !unread_bells_.empty());
    draw_util(new_tab_btn_, "+");
    draw_util(find_btn_, tr("Find"), current()->search_open());
    draw_util(zoom_out_btn_, "A-");
    draw_util(zoom_in_btn_, "A+");
    draw_util(clear_btn_, tr("Clear"));
    draw_util(prefs_btn_, tr("Prefs"), prefs_win_ && prefs_win_->is_visible());

    for (const auto &[tab, box, close_box] : tab_hits_) {
        bool active = tab == current();
        if (active) {
            painter.fill_rounded_rect({box.x, box.y, box.width, box.height + ui_px(4)}, ui_px(7), pal.bg);
            painter.fill_rect({box.x + ui_px(8), box.y + 1, std::max(4, box.width - ui_px(16)), ui_px(2)}, pal.accent);
        } else {
            painter.fill_rounded_rect({box.x, box.y + ui_px(2), box.width, box.height - ui_px(4)},
                                      ui_px(6), theme.control_bg().with_opacity(0.75f));
        }

        int end = close_box.is_empty() ? box.right() : close_box.x;
        Rect label{box.x + ui_px(8), box.y, end - box.x - ui_px(10), box.height};
        if (has_bell(tab)) {
            int size = ui_px(8);
            painter.fill_rounded_rect({label.x, box.y + (box.height - size) / 2, size, size}, size / 2, pal.accent);
            label.x += ui_px(12);
            label.width -= ui_px(12);
        }
        painter.push_clip(label);
        painter.draw_text(label, tab_caption(*tab).text(), theme.caption_font(), active ? pal.fg : theme.text_secondary(),
                          TextAlignment::Left, VerticalAlignment::Center);
        painter.pop_clip();
        if (!close_box.is_empty()) draw_symbol(painter, Symbol::Close, close_box.shrunk_by({ui_px(3)}), theme.text_muted());
    }
    int slot = insertion_slot();
    if (slot >= 0) {
        int x = slot ? tab_hits_[slot - 1].box.right() + ui_px(2) : tab_hits_.front().box.x - ui_px(2);
        painter.fill_rect({x - ui_px(1), ui_px(2), ui_px(3), tab_bar_rect_.height - ui_px(4)}, pal.accent);
    }
    tabs_painted_ = true;
}

void TerminalTabs::on_mouse_wheel(MouseEvent &event) {
    if (tabs_.empty() || dialog_->is_visible() || closing_window_ || !tab_bar_rect_.contains(event.pos())) return;
    if (drag_timer_) drag_pos_ = event.pos();
    scroll_tabs(event.wheel() < 0 ? -1 : 1);
    event.accept();
}

void TerminalTabs::on_mouse_down(MouseEvent &event) {
    cancel_drag();
    if (tabs_.empty() || dialog_->is_visible() || closing_window_) return;
    if (tabs_painted_ && tab_bar_rect_.contains(event.pos()) && event.button() == MouseButton::Right) {
        if (new_tab_btn_.contains(event.pos())) return choose_directory();
        for (const auto &hit : tab_hits_)
            if (hit.box.contains(event.pos())) return rename_tab(hit.tab);
        return;
    }
    sync_pane_focus();
    auto tab = current();
    // A partial restore does not yet contain every leaf of a divider.
    if (restore_dirs_.empty() && event.button() == MouseButton::Left) {
        for (const auto &bar : dividers_) if (bar.box.contains(event.pos())) {
            resizing_ = bar;
            event.accept();
            return;
        }
    }
    if (tab_bar_visible() && tab_bar_rect_.contains(event.pos()) && event.button() == MouseButton::Left) {
        if (sessions_btn_.contains(event.pos())) return toggle_sessions();
        hide_sessions();
        if (prev_btn_.contains(event.pos())) return scroll_tabs(-1);
        if (next_btn_.contains(event.pos())) return scroll_tabs(1);
        if (!tabs_painted_) return;
        if (new_tab_btn_.contains(event.pos())) { add_tab(); return; }
        if (find_btn_.contains(event.pos())) { tab->toggle_search(); return; }
        if (zoom_out_btn_.contains(event.pos())) { tab->zoom(-1); return; }
        if (zoom_in_btn_.contains(event.pos())) { tab->zoom(1); return; }
        if (clear_btn_.contains(event.pos())) { tab->clear_active(); return; }
        if (prefs_btn_.contains(event.pos())) { open_preferences(); return; }
        for (const auto &hit : tab_hits_) {
            if (hit.close_box.contains(event.pos())) return request_close(hit.tab, {}, false, {}, true);
            if (hit.box.contains(event.pos())) {
                auto it = std::find_if(tabs_.begin(), tabs_.end(), [&](auto &t) { return t.selected == hit.tab; });
                if (it == tabs_.end()) return;
                auto source = it->selected; // switch_tab rebuilds tab_hits_.
                switch_tab(static_cast<int>(it - tabs_.begin()));
                if (!source->closing() && tabs_.size() > 1) {
                    dragged_ = source;
                    drag_pos_ = event.pos();
                }
                return;
            }
        }
        return;
    }
}

namespace {
// Only the worker accesses the result and merge state between start and join.
struct PreferenceSave {
    const TerminalProfile draft, base;
    TerminalMerge merge;
    TerminalProfile published;
    ProfileSave result{ProfileSave::Failed};
    std::string error;
    std::atomic<bool> done{false};

    PreferenceSave(const TerminalProfile &local, const TerminalProfile &saved) : draft(local), base(saved) {}

    void run() {
        result = ProfileSave::Failed;
        for (int attempt = 0; ; ++attempt) {
            // ProfileIO takes a nonblocking exclusive lock. Back off only on
            // contention, and revalidate all reviewed choices on each retry.
            errno = 0;
            result = merge.awaiting_confirmation()
                ? TerminalProfiles::recover(merge, error, published)
                : TerminalProfiles::publish(draft, base, error, merge, {}, published);
            if (result != ProfileSave::Failed || (errno != EAGAIN && errno != EWOULDBLOCK) || attempt >= 40) break;
            usleep(50000);
        }
        done = true;
    }
};
} // namespace

void TerminalTabs::open_preferences() {
    if (closing_window_) return;
    class PrefsRoot final : public Widget {
    public:
        explicit PrefsRoot(std::function<void(ResumeClose)> hide)
            : Widget("TermPrefs"), hide_(std::move(hide)) {
            controls_.set_translator(tr);
            reload();
            connection_ = TerminalProfiles::instance().changed.connect([this] {
                if (!job_ && !dialog_->is_visible() && error_.empty() && controls_.draft() == saved_) reload();
            });
            reload_btn_->on_click.connect([this] { if (!timer_ && !resume_) reload(); });
            cancel_btn_->on_click.connect([this] { hide_panel(); });
            dialog_->on_dismissed.connect([this] {
                resolving_ = false;
                if (!resume_) return;
                // DialogPanel dismisses before dispatching either action.
                // Only Cancel/Escape leaves no worker or next decision.
                Application::instance()->set_timeout(0, [weak = weak_from_this()] {
                    auto self = std::dynamic_pointer_cast<PrefsRoot>(weak.lock());
                    if (self && self->resume_ && !self->timer_ && !self->dialog_->is_visible())
                        self->hide_panel();
                });
            });
            save_btn_->set_style(ButtonStyle::Primary);
            save_btn_->on_click.connect([this] {
                if (timer_ || dialog_->is_visible()) return;
                retry();
            });
            for (const auto &row : controls_.rows()) add_child(row.control);
            add_child(reload_btn_);
            add_child(cancel_btn_);
            add_child(save_btn_);
            add_child(dialog_);
        }

        ~PrefsRoot() override {
            TerminalProfiles::instance().changed.disconnect(connection_);
            // Closing the panel only hides it. At application teardown drain
            // the worker before releasing its snapshots or exiting libc.
            if (timer_) {
                if (auto app = Application::instance()) app->cancel_timer(timer_);
                pthread_join(worker_, nullptr);
            }
        }

        bool defer_exit(ResumeClose resume) {
            if (!job_) return false;
            if (!resume_) dialog_->dismiss();
            resume_ = std::move(resume);
            set_busy(timer_ != 0);
            window()->show();
            if (!timer_) decide();
            return true;
        }

        void hide_panel() {
            resume_ = {};
            dialog_->dismiss();
            set_busy(timer_ != 0);
            hide_({});
        }

        void window_close() {
            // Logout can send WM_DELETE_WINDOW to both windows, in either
            // order. It is not consent to abandon a pending publication.
            if (!resume_) hide_panel();
        }

        void language_changed() {
            window()->set_title(tr("SzponTerm Preferences"));
            controls_.set_translator(tr);
            reload_btn_->set_text(tr("Reload"));
            if (resolving_) {
                auto *focus = window()->focused_widget();
                resolve();
                if (focus) focus->set_focus();
            } else dialog_->refresh_labels();
            refresh_buttons(timer_ != 0);
        }

        void opened() {
            if (!job_) reload();
            if (!timer_ && job_ && job_->merge.conflicted() && !dialog_->is_visible()) resolve();
        }

    private:
        void retry() {
            // A failed pre-publication save can still be edited. Never
            // replace a recorded publication with the controls' snapshot.
            if (!job_ || (!job_->merge.awaiting_confirmation() && !(job_->draft == controls_.draft())))
                job_ = std::make_unique<PreferenceSave>(controls_.draft(), saved_);
            if (job_->merge.conflicted()) return resolve();
            save();
        }

        void complete() {
            job_.reset();
            auto resume = std::move(resume_);
            resume_ = {};
            set_busy(false);
            hide_(std::move(resume));
        }

        void decide() {
            if (dialog_->is_visible()) return;
            bool conflict = job_->merge.conflicted();
            auto title = conflict ? msg("Conflicting terminal preferences") :
                job_->result == ProfileSave::PublishedUnsynced ? msg("Profile sync not confirmed") :
                job_->merge.awaiting_confirmation() || job_->result == ProfileSave::Indeterminate ?
                    msg("Profile publication not confirmed") : msg("Preferences not saved");
            dialog_->present(title, diagnostic(error_) + msg("\nExiting now may lose changes. Cancel to stay."),
                conflict ? msg("Review") : msg("Retry"), [this] { retry(); }, msg("Exit anyway"), [this] { complete(); });
        }

        void set_busy(bool busy) {
            bool pending = !busy && job_ && job_->merge.awaiting_confirmation();
            for (const auto &row : controls_.rows()) row.control->set_enabled(loaded_ && !busy && !pending);
            reload_btn_->set_enabled(!busy && !resume_);
            save_btn_->set_enabled(loaded_ && !busy);
            refresh_buttons(busy);
            if (busy) cancel_btn_->set_focus();
        }

        void refresh_buttons(bool busy) {
            bool pending = !busy && job_ && job_->merge.awaiting_confirmation();
            save_btn_->set_text(pending ? (job_->merge.conflicted() ? tr("Review") : tr("Retry")) : tr("Save"));
            cancel_btn_->set_text(resume_ ? tr("Stay open") : job_ ? tr("Hide") : tr("Cancel"));
            update();
        }

        void save() {
            if (timer_) return;
            job_->done = false;
            if (pthread_create(&worker_, nullptr, [](void *data) -> void * {
                    static_cast<PreferenceSave *>(data)->run();
                    return nullptr;
                }, job_.get())) {
                error_ = "Could not start save worker. Retry saving.";
                set_busy(false);
                if (resume_) decide();
                return;
            }
            error_.clear();
            timer_ = Application::instance()->set_interval(25, [weak = weak_from_this()] {
                auto self = std::dynamic_pointer_cast<PrefsRoot>(weak.lock());
                if (self && self->timer_ && self->job_->done) self->finish();
            });
            set_busy(true);
        }

        void resolve() {
            resolving_ = true;
            job_->merge.resolve(*dialog_, [this] { save(); }, tr);
            if (auto cancel = std::dynamic_pointer_cast<Button>(dialog_->children().front()))
                cancel->set_text(tr("Cancel"));
        }

        void finish() {
            Application::instance()->cancel_timer(timer_);
            pthread_join(worker_, nullptr);
            auto result = job_->result;
            if (result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced) {
                // A newer Settings publication may already have reached the
                // watcher. Refresh from the current path rather than regress it.
                TerminalProfiles::instance().refresh();
                if (result == ProfileSave::Saved) {
                    saved_ = job_->published;
                    controls_.load(saved_);
                }
            }
            timer_ = 0;
            error_ = std::move(job_->error);
            if (result == ProfileSave::Indeterminate && error_.empty())
                error_ = "Save unconfirmed. Retry to check the profile or reload from disk.";
            if (result == ProfileSave::Saved) return complete();
            set_busy(false);
            if (resume_) return decide();
            if (window()->is_visible() && job_->merge.conflicted()) resolve();
        }

        void reload() {
            ProfileRead state;
            TerminalMerge recovery;
            std::string warning;
            auto disk = TerminalProfiles::instance().read(&state, recovery, warning);
            if (state == ProfileRead::Unreadable || state == ProfileRead::Conflict) {
                loaded_ = false;
                error_ = "Cannot read terminal.conf. Retry loading.";
                set_busy(false);
                return;
            }
            job_.reset();
            saved_ = std::move(disk);
            controls_.load(saved_);
            error_ = std::move(warning);
            if (recovery.awaiting_confirmation()) {
                // The controls show the current disk snapshot. Retry uses only
                // the verified intent, including any field decisions reviewed.
                job_ = std::make_unique<PreferenceSave>(saved_, saved_);
                job_->merge = std::move(recovery);
            }
            loaded_ = job_ || error_.empty();
            set_busy(false);
        }

        void arrange(Rect b) override {
            Widget::arrange(b);
            int pad = ui_px(18);
            int y = ui_px(56);
            int row_h = ui_px(42);
            int ctrl_w = std::clamp(width() * 52 / 100, ui_px(160), ui_px(280));
            int ch = ThemeManager::instance().control_height();
            for (const auto &row : controls_.rows()) {
                int cw = dynamic_cast<Switch *>(row.control.get()) ? ui_px(56) : ctrl_w;
                row.control->arrange({width() - pad - cw, y + (row_h - ch) / 2, cw, ch});
                y += row_h;
            }
            int bw = ui_px(88);
            int by = height() - pad - ch;
            reload_btn_->arrange({pad, by, bw, ch});
            save_btn_->arrange({width() - pad - bw, by, bw, ch});
            cancel_btn_->arrange({save_btn_->pos().x - ui_px(8) - bw, by, bw, ch});
            dialog_->arrange({0, 0, width(), height()});
        }

    protected:
        void on_paint(Painter &painter) override {
            auto &theme = current_theme();
            painter.fill_rect({0, 0, width(), height()}, theme.background());
            int pad = ui_px(18);
            painter.draw_text({pad, ui_px(14), width() - 2 * pad, ui_px(26)},
                              tr("SzponTerm Preferences"), theme.title_font(), theme.text_primary());
            painter.fill_rect({pad, ui_px(46), width() - 2 * pad, 1}, theme.surface_border());

            for (const auto &row : controls_.rows()) {
                painter.draw_text({pad, row.control->pos().y, width() / 2, row.control->height()},
                                  tr(row.label), theme.default_font(), theme.text_primary(),
                                  TextAlignment::Left, VerticalAlignment::Center);
            }
            painter.draw_text({pad, save_btn_->pos().y - ui_px(28), width() - 2 * pad, ui_px(24)},
                              timer_ ? tr("Saving preferences…") : reason_text(error_), theme.caption_font(),
                              timer_ ? theme.text_primary() : theme.danger());
        }

    private:
        TerminalControls controls_;
        TerminalProfile saved_;
        std::unique_ptr<PreferenceSave> job_;
        pthread_t worker_{};
        TimerId timer_{};
        bool loaded_{};
        ConnectionId connection_{};
        std::function<void(ResumeClose)> hide_;
        ResumeClose resume_;
        bool resolving_{};
        std::shared_ptr<TerminalDialog> dialog_{std::make_shared<TerminalDialog>()};
        std::string error_;
        std::shared_ptr<Button> reload_btn_{std::make_shared<Button>(tr("Reload"))};
        std::shared_ptr<Button> cancel_btn_{std::make_shared<Button>(tr("Cancel"))};
        std::shared_ptr<Button> save_btn_{std::make_shared<Button>(tr("Save"))};
    };

    if (prefs_win_) {
        auto *root = static_cast<PrefsRoot *>(prefs_win_->root_widget());
        bool reopening = !prefs_win_->is_visible();
        prefs_win_->show();
        if (reopening) root->opened();
        return;
    }
    prefs_win_ = std::make_shared<Window>(Size{ui_px(540), ui_px(520)}, tr("SzponTerm Preferences"));
    prefs_win_->set_app_id("szponterm");
    auto root = std::make_shared<PrefsRoot>([weak = weak_from_this()](ResumeClose resume) {
        auto self = std::dynamic_pointer_cast<TerminalTabs>(weak.lock());
        if (!self) return;
        self->prefs_win_->hide();
        self->update();
        if (!self->waiting_preferences_) return;
        self->waiting_preferences_ = false;
        if (resume) return resume();
        if (self->retired_) {
            self->retired_ = self->closing_window_ = false;
            self->add_tab();
        } else if (self->tabs_.size() == 1 && self->tabs_.front().panes.size() == 1 && self->current()->finished() &&
                   self->shell_dirs_.count(self->current().get())) {
            // Keep the exited shell's output and give the user a live PTY.
            self->add_tab();
        }
    });
    prefs_win_->set_close_guard([root] { root->window_close(); return false; });
    refresh_preferences_ = [root] { root->language_changed(); };
    defer_exit_ = [root](ResumeClose resume) { return root->defer_exit(std::move(resume)); };
    prefs_win_->set_root_widget(root);
    prefs_win_->show();
}

} // namespace SzponTerm
