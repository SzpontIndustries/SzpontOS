#include <SzpontTerminal/TerminalProfile.hpp>
#include <SzpontTerminal/TerminalAppearance.h>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontUI/Widgets/Controls.hpp>
#include <fcntl.h>
#include <set>
#include <sys/stat.h>
#include <unistd.h>
#include "TerminalProfileJournal.hpp"

namespace SzpontTerminal {
using namespace SzpontUI;
using namespace SzpontUI::ProfileIO;

bool operator==(const TerminalProfile &a, const TerminalProfile &b) {
    return a.font_size == b.font_size && a.cursor_style == b.cursor_style &&
           a.cursor_blink == b.cursor_blink && a.palette == b.palette &&
           a.scrollback == b.scrollback && a.tab_mode == b.tab_mode &&
           a.status_bar == b.status_bar && a.padding == b.padding &&
           a.shell == b.shell;
}

namespace {
std::string display(int value) { return std::to_string(value); }
std::string display(bool value) { return value ? "On" : "Off"; }
const std::string &display(const std::string &value) { return value; }

bool same_object(const file_version_t &a, const file_version_t &b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode &&
           a.generation == b.generation;
}

bool same_version(const file_version_t &a, const file_version_t &b) {
    return same_object(a, b) && a.changes == b.changes;
}

// Pin the directory across the barrier, and verify both names again afterwards.
ProfileSave confirm(const std::string &dir, const file_version_t &parent,
                    const file_version_t &version, std::string &error) {
    error = "Profile changed or unavailable. Retry to check the save.";
    int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return ProfileSave::Indeterminate;
    auto attached = [&] {
        file_version_t opened{}, named{}, target{};
        return !fversion(fd, &opened) && same_object(opened, parent) &&
               !szpont_lversion((dir + "/terminal.conf").c_str(), &target) && same_version(target, version) &&
               !szpont_lversion(dir.c_str(), &named) && same_version(opened, named);
    };
    bool valid = attached();
    bool synced = valid && !fsync(fd);
    valid = valid && attached();
    if (close(fd)) synced = false;
    if (!valid) return ProfileSave::Indeterminate;
    if (!synced) {
        error = "Applied. Retry to finish syncing the profile.";
        return ProfileSave::PublishedUnsynced;
    }
    error.clear();
    return ProfileSave::Saved;
}

bool executable(const std::string &path, struct stat &st) {
    if (path.empty() || path.size() >= 128 || path.front() != '/' || path.back() == '/' ||
        trim(path) != path) return false;
    for (unsigned char c : path) if (c < 32 || c == 127) return false;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) &&
           faccessat(AT_FDCWD, path.c_str(), X_OK, AT_EACCESS) == 0;
}

const char *appearance_error(const TerminalProfile &p) {
    if (p.font_size < 10 || p.font_size > 28) return "Font size must be 10–28 px.";
    if (p.scrollback < 500 || p.scrollback > 20000) return "History must be 500–20000 lines.";
    if ((p.cursor_style != "block" && p.cursor_style != "underline" && p.cursor_style != "beam") ||
        (p.palette != "theme" && p.palette != "emerald" && p.palette != "cyber" && p.palette != "contrast") ||
        (p.tab_mode != "always" && p.tab_mode != "multiple" && p.tab_mode != "never") ||
        (p.padding != "compact" && p.padding != "normal" && p.padding != "relaxed"))
        return "Invalid terminal appearance.";
    return nullptr;
}

bool load_terminal(int fd, TerminalProfile &profile) {
    Entries values;
    if (!read_ini(fd, values)) return false;
    if (!values.count("font_size") && !values.count("scrollback") && !values.count("cursor_blink") &&
        !values.count("status_bar") && !values.count("cursor_style") && !values.count("palette") &&
        !values.count("tab_mode") && !values.count("padding") && !values.count("shell")) return false;
    auto flag = [&](const char *key, bool &value) {
        if (!values.count(key)) return true;
        const auto &text = values[key];
        if (text == "true" || text == "1") value = true;
        else if (text == "false" || text == "0") value = false;
        else return false;
        return true;
    };
    if ((values.count("font_size") && !integer(values["font_size"], 10, 28, profile.font_size)) ||
        (values.count("scrollback") && !integer(values["scrollback"], 500, 20000, profile.scrollback)) ||
        !flag("cursor_blink", profile.cursor_blink) || !flag("status_bar", profile.status_bar)) return false;
    if (values.count("cursor_style")) profile.cursor_style = values["cursor_style"];
    if (values.count("palette")) profile.palette = values["palette"];
    if (values.count("tab_mode")) profile.tab_mode = values["tab_mode"];
    if (values.count("padding")) profile.padding = values["padding"];
    if (values.count("shell")) profile.shell = values["shell"];
    return !appearance_error(profile);
}
} // namespace

bool shell_available(const std::string &path) {
    struct stat st {};
    return executable(path, st);
}

std::vector<std::string> installed_shells() {
    std::vector<std::string> paths;
    std::set<std::pair<dev_t, ino_t>> seen;
    auto add = [&](const std::string &path) {
        struct stat st {};
        if (executable(path, st) && seen.emplace(st.st_dev, st.st_ino).second)
            paths.push_back(path);
    };
    int fd = open("/etc/shells", O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat info {};
    if (fd >= 0 && !fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size > 0 && info.st_size <= 65536) {
        std::string data(info.st_size, '\0');
        size_t used = 0;
        while (used < data.size()) {
            auto n = read(fd, data.data() + used, data.size() - used);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            used += n;
        }
        // Never interpret a truncated line as a different executable.
        for (size_t pos = 0; used == data.size() && pos < used;) {
            auto end = data.find('\n', pos);
            if (end == std::string::npos) end = used;
            auto line = data.substr(pos, end - pos);
            pos = end + 1;
            auto comment = line.find('#');
            if (comment != std::string::npos) line.resize(comment);
            auto path = trim(line);
            if (path.find_first_of(" \t") == std::string::npos) add(path);
        }
    }
    if (fd >= 0) close(fd);
    if (paths.empty()) add("/bin/sh");
    return paths;
}

TerminalProfiles &TerminalProfiles::instance() {
    static TerminalProfiles profiles;
    return profiles;
}

TerminalProfiles::TerminalProfiles() {
    ThemeManager::instance().attach_profile([this](bool background) -> ThemeManager::ProfileInstall {
        // Recovery may sync a directory. Never run it in the X11 watcher or
        // touch the live profile from the worker. A rename invalidates this
        // scan and the manager will collect the resulting pair again.
        if (TerminalProfileJournal::possible(profile_directory())) {
            if (!background) return {};
            TerminalMerge merge;
            TerminalProfile published;
            std::string error;
            recover(merge, error, published);
        }
        ProfileRead status;
        auto next = read_profile("terminal", TerminalProfile{}, load_terminal, &status);
        if (status != ProfileRead::Loaded && status != ProfileRead::Missing) return {};
        auto runtime = next;
        if (!shell_available(runtime.shell)) runtime.shell = "/bin/sh";
        return [this, next = std::move(next), runtime = std::move(runtime)]() mutable {
            if (next == profile_ && runtime == runtime_) return false;
            profile_ = std::move(next);
            runtime_ = std::move(runtime);
            return true;
        };
    }, [this] { changed(); });
}

TerminalProfile TerminalProfiles::read() const {
    return read(nullptr);
}

TerminalProfile TerminalProfiles::read(ProfileRead *status) const {
    TerminalMerge merge;
    std::string error;
    return read(status, merge, error);
}

TerminalProfile TerminalProfiles::read(ProfileRead *status, TerminalMerge &merge, std::string &error) const {
    if (merge.awaiting_confirmation() || TerminalProfileJournal::possible(profile_directory())) {
        CommittedRead recovery;
        if (!recovery.begin()) {
            if (status) *status = ProfileRead::Conflict;
            return profile_;
        }
        TerminalProfile published;
        recover(merge, error, published);
    }
    // Standalone recovery can itself replace terminal.conf and its intent.
    CommittedRead read;
    if (read.begin()) {
        auto next = read_profile("terminal", profile_, load_terminal, status);
        if (read.stable()) return next;
    }
    if (status) *status = ProfileRead::Conflict;
    return profile_;
}

void TerminalProfiles::refresh() {
    ThemeManager::instance().refresh_profile(true);
}

void TerminalMerge::resolve(DialogPanel &dialog, std::function<void()> resume, const TerminalTranslate &translate) {
    auto tr = [&](const char *s) { return translate ? translate(s) : std::string(s); };
    dialog.present(tr("Terminal") + ": " + tr(field_.c_str()),
                   tr("Local: ") + local_value_ + tr("\nExternal: ") + disk_value_, tr("Keep mine"), [this, resume] {
        mine_ |= pending_;
        resume();
    }, tr("Use disk"), [this, resume] {
        theirs_ |= pending_;
        resume();
    });
}

bool TerminalProfiles::prepare(const TerminalProfile &profile, const TerminalProfile &base,
                               TerminalMerge &m, std::string &error) const {
    return prepare_disk(profile, base, m, error);
}

bool TerminalProfiles::prepare_disk(const TerminalProfile &profile, const TerminalProfile &base,
                                    TerminalMerge &m, std::string &error) {
    ProfileRead state;
    auto disk = read_profile("terminal", TerminalProfile{}, load_terminal, &state);
    if (state == ProfileRead::Unreadable || state == ProfileRead::Conflict) {
        m.pending_ = 0;
        error = state == ProfileRead::Conflict ? "Terminal changed during loading." : "Cannot read terminal.conf.";
        return false;
    }
    return merge_disk(profile, base, disk, m, error);
}

bool TerminalProfiles::merge_disk(const TerminalProfile &profile, const TerminalProfile &base,
                                  const TerminalProfile &disk, TerminalMerge &m, std::string &error) {
    m.pending_ = 0;
    if (auto reason = appearance_error(profile)) {
        error = reason;
        return false;
    }
    m.merged_ = disk;
    unsigned bit = 1;
    auto merge = [&](const char *name, auto member) {
        unsigned field = bit;
        bit <<= 1;
        const auto &local = profile.*member, &external = disk.*member;
        // An unrelated edit does not invalidate a reviewed field.
        if (m.base_.*member != base.*member || m.local_.*member != local || m.disk_.*member != external) {
            m.mine_ &= ~field;
            m.theirs_ &= ~field;
        }
        if (local == base.*member || local == external || (m.theirs_ & field)) return;
        if (external == base.*member || (m.mine_ & field)) {
            m.merged_.*member = local;
        } else if (!m.pending_) {
            m.pending_ = field;
            m.field_ = name;
            m.local_value_ = display(local);
            m.disk_value_ = display(external);
        }
    };
    merge("Font size", &TerminalProfile::font_size);
    merge("Cursor style", &TerminalProfile::cursor_style);
    merge("Blinking cursor", &TerminalProfile::cursor_blink);
    merge("Color palette", &TerminalProfile::palette);
    merge("Scrollback lines", &TerminalProfile::scrollback);
    merge("Tab bar", &TerminalProfile::tab_mode);
    merge("Status bar", &TerminalProfile::status_bar);
    merge("Inner padding", &TerminalProfile::padding);
    merge("Shell (new tabs)", &TerminalProfile::shell);
    m.base_ = base;
    m.local_ = profile;
    m.disk_ = disk;
    if (m.conflicted()) {
        error = "Terminal conflict: " + m.field_;
        return false;
    }
    // Preserve an unavailable disk path on unrelated edits, but recheck any
    // replacement both at preflight and under the publication lock.
    if (m.merged_.shell != disk.shell && !shell_available(m.merged_.shell)) {
        error = "Choose an executable shell by absolute path.";
        return false;
    }
    error.clear();
    return true;
}

ProfileSave TerminalProfiles::save(const TerminalProfile &profile, const TerminalProfile &base,
                                   std::string &error) {
    return save(profile, base, error, retry_);
}

ProfileSave TerminalProfiles::save(const TerminalProfile &draft, const TerminalProfile &base,
                                   std::string &error, TerminalMerge &merge, Stage stage) {
    TerminalProfile published;
    auto result = publish(draft, base, error, merge, stage, published);
    if (result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced) refresh();
    return result;
}

ProfileSave TerminalProfiles::publish(const TerminalProfile &draft, const TerminalProfile &base,
                                      std::string &error, TerminalMerge &merge, Stage stage, TerminalProfile &published) {
    const bool retry = !stage && merge.awaiting_confirmation();
    return transact(draft, base, error, merge, std::move(stage), published, retry);
}

ProfileSave TerminalProfiles::recover(TerminalMerge &merge, std::string &error, TerminalProfile &published) {
    if (!merge.awaiting_confirmation() && !TerminalProfileJournal::possible(profile_directory())) {
        error.clear();
        return ProfileSave::Saved;
    }
    return transact({}, {}, error, merge, {}, published, true);
}

ProfileSave TerminalProfiles::transact(TerminalProfile draft, TerminalProfile base, std::string &error,
                                       TerminalMerge &merge, Stage stage, TerminalProfile &published, bool recovery) {
    merge.pending_ = 0;
    auto &pending = merge.publication_;
    const auto dir = profile_directory();
    ProfileFile file("terminal");
    TerminalProfile current;
    file_version_t observed{}, parent{};
    auto state = file.open_locked(true);
    if (state == ProfileRead::Loaded) {
        state = file.snapshot([&](int fd, const std::string &) {
            return !fversion(fd, &observed) && load_terminal(fd, current);
        });
    }
    if (state == ProfileRead::Unreadable || state == ProfileRead::Conflict) {
        error = "Cannot lock or read terminal.conf. Retry saving.";
        return state == ProfileRead::Conflict ? ProfileSave::Conflict : ProfileSave::Failed;
    }
    if (szpont_lversion(dir.c_str(), &parent) ||
        (pending && (dir != pending->directory || !same_object(parent, pending->parent)))) {
        error = "Profile directory changed. Reload before saving.";
        return pending ? ProfileSave::Indeterminate : ProfileSave::Failed;
    }

    TerminalProfileJournal journal(dir, parent);
    TerminalProfile confirmed;
    if (!stage && !journal.load(confirmed)) {
        error = "Invalid terminal save record. Check .terminal.intent and reload.";
        return ProfileSave::Indeterminate;
    }
    if (journal.active() && (!recovery || (pending && !same_version(pending->staged, journal.staged())))) {
        error = "Another terminal save is pending. Reload preferences.";
        return ProfileSave::Conflict;
    }
    auto finish = [&](ProfileSave result, bool discard = false) {
        if (result == ProfileSave::Saved && journal.active() && !journal.clear(discard)) {
            error = "Profile saved. Retry to finish journal cleanup.";
            return ProfileSave::PublishedUnsynced;
        }
        if (result == ProfileSave::Saved) pending.reset();
        return result;
    };
    if (recovery) {
        if (!journal.active() && !pending) {
            error.clear();
            return ProfileSave::Saved;
        }
        TerminalProfile candidate;
        auto placement = journal.active() ? journal.draft(candidate) : ProfileRead::Missing;
        if (placement == ProfileRead::Unreadable) {
            error = "Cannot verify the staged terminal profile. Reload preferences.";
            return ProfileSave::Indeterminate;
        }
        if (placement == ProfileRead::Missing) {
            // Rename consumed the staging name. Another process may already
            // have confirmed it, or Settings may have superseded it since.
            auto expected = journal.active() ? journal.staged() : pending->staged;
            if (!same_version(observed, expected)) {
                if (journal.active() && !journal.clear()) {
                    error = "Cannot retire the previous terminal save. Retry loading.";
                    return ProfileSave::Indeterminate;
                }
                error = "Terminal save superseded. Reload to use the latest profile.";
                return ProfileSave::Conflict;
            }
            if (pending && !(current == pending->candidate)) {
                error = "Unexpected terminal profile contents. Reload before saving.";
                return ProfileSave::Indeterminate;
            }
            published = current;
            if (!pending) pending = TerminalMerge::Publication{current, current, confirmed, dir, parent, observed};
            return finish(confirm(dir, parent, observed, error));
        }

        // Only a still-named, version-matched stage proves that the rename
        // never happened. Merge its delta against the actual pre-save disk.
        draft = candidate;
        base = confirmed;
        pending = TerminalMerge::Publication{candidate, draft, base, dir, parent, journal.staged()};
        if (!merge_disk(draft, base, current, merge, error))
            return merge.conflicted() ? ProfileSave::Conflict : ProfileSave::Failed;
        if (current == merge.merged_ && (state != ProfileRead::Missing || !journal.original(observed))) {
            published = current;
            auto result = state == ProfileRead::Missing ? ProfileSave::Saved : confirm(dir, parent, observed, error);
            return finish(result, true);
        }
        if (journal.original(observed) && current == base && merge.merged_ == candidate) {
            if (!journal.install()) {
                error = "Cannot verify terminal publication. Retry loading.";
                return ProfileSave::Indeterminate;
            }
            published = candidate;
            return finish(confirm(dir, parent, journal.staged(), error));
        }
        // A different disk snapshot requires a new, atomically substituted
        // intent. Keep the old one until its replacement is durable.
    }

    // Settings supplies its own staging hook and owns its rollback journal.
    if (stage && pending && same_version(observed, pending->staged)) {
        if (!(current == pending->candidate)) {
            error = "Unexpected terminal profile contents. Reload before saving.";
            return ProfileSave::Indeterminate;
        }
        auto result = confirm(dir, parent, observed, error);
        if (result == ProfileSave::Indeterminate) return result;
        published = current;
        if (result != ProfileSave::Saved) return result;
        if (draft == pending->draft && base == pending->base) {
            pending.reset();
            return result;
        }
    }
    bool recovering = pending.has_value();
    if (!recovery) pending.reset();
    if (!recovery && !merge_disk(draft, base, current, merge, error))
        return merge.conflicted() ? ProfileSave::Conflict : ProfileSave::Failed;
    if (state == ProfileRead::Loaded && current == merge.merged_ && (recovering || !stage)) {
        published = current;
        auto result = confirm(dir, parent, observed, error);
        if (result != ProfileSave::Saved)
            pending = TerminalMerge::Publication{current, draft, base, dir, parent, observed};
        return result;
    }

    auto write = [&](FILE *file) {
        const auto &profile = merge.merged_;
        return fprintf(file,
                    "font_size=%d\ncursor_style=%s\ncursor_blink=%s\npalette=%s\n"
                    "scrollback=%d\ntab_mode=%s\nstatus_bar=%s\npadding=%s\nshell=%s\n",
                    profile.font_size, profile.cursor_style.c_str(),
                    profile.cursor_blink ? "true" : "false", profile.palette.c_str(),
                    profile.scrollback, profile.tab_mode.c_str(),
                    profile.status_bar ? "true" : "false", profile.padding.c_str(),
                    profile.shell.c_str()) >= 0;
    };
    TerminalMerge::Publication attempt{{}, draft, base, dir, parent, {}};
    auto result = file.publish(write, stage, error, [&](int fd, const std::string &temp) {
        file_version_t named{};
        return !szpont_lversion(dir.c_str(), &named) && same_object(parent, named) &&
               !fversion(fd, &attempt.staged) && load_terminal(fd, attempt.candidate) &&
               attempt.candidate == merge.merged_ &&
               (stage || journal.store(current, observed, attempt.staged, temp));
    });
    if (result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced) published = attempt.candidate;
    if (journal.active() && same_version(journal.staged(), attempt.staged)) {
        // ProfileFile removes its temporary file on a definite pre-commit
        // failure. Leave the editor's draft editable for a fresh attempt.
        if (result == ProfileSave::Failed && !recovery && journal.clear()) {
            pending.reset();
            return result;
        }
        pending = attempt;
        return finish(result);
    }
    if (stage && (result == ProfileSave::PublishedUnsynced || result == ProfileSave::Indeterminate))
        pending = std::move(attempt);
    return result;
}

} // namespace SzpontTerminal

extern "C" void szpont_terminal_appearance_init() {
    SzpontUI::ThemeManager::instance().enable_profile();
}

extern "C" int szpont_terminal_appearance_fd() {
    return SzpontUI::ThemeManager::instance().watch_fd();
}

extern "C" void szpont_terminal_appearance_read(szpont_terminal_appearance *colors) {
    auto &manager = SzpontUI::ThemeManager::instance();
    manager.refresh_profile(true);
    auto &theme = manager.current();
    colors->background = theme.background().to_argb();
    colors->foreground = theme.text_primary().to_argb();
    colors->cursor = theme.accent().to_argb();
    colors->cursor_text = theme.accent_text().to_argb();
}
