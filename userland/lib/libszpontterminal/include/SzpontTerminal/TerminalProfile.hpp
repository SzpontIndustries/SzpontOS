#pragma once

#include <SzpontUI/Theme/Theme.hpp>
#include <cstdio>
#include <functional>
#include <optional>
#include <vector>

namespace SzpontUI { class DialogPanel; }

namespace SzpontTerminal {

std::vector<std::string> installed_shells();
bool shell_available(const std::string &path);
using TerminalTranslate = std::function<std::string(const char *)>;

struct TerminalProfile {
    int font_size{14};
    std::string cursor_style{"block"};
    bool cursor_blink{true};
    std::string palette{"theme"};
    int scrollback{5000};
    std::string tab_mode{"always"};
    bool status_bar{true};
    std::string padding{"normal"};
    std::string shell{"/bin/sh"};
};

bool operator==(const TerminalProfile &a, const TerminalProfile &b);

// One Apply operation. Choices are valid only for the snapshots reviewed.
class TerminalMerge {
public:
    bool conflicted() const { return pending_ != 0; }
    bool awaiting_confirmation() const { return publication_.has_value(); }
    void resolve(SzpontUI::DialogPanel &dialog, std::function<void()> resume,
                 const TerminalTranslate &translate = {});

private:
    friend class TerminalProfiles;
    struct Publication {
        TerminalProfile candidate, draft, base;
        std::string directory;
        file_version_t parent{}, staged{};
    };
    std::optional<Publication> publication_;
    TerminalProfile base_, local_, disk_, merged_;
    unsigned mine_{}, theirs_{}, pending_{};
    std::string field_, local_value_, disk_value_;
};

class TerminalProfiles {
public:
    static TerminalProfiles &instance();
    // Sessions use the launchable profile; editors merge the original disk path.
    const TerminalProfile &current() const { return runtime_; }
    TerminalProfile read() const;
    TerminalProfile read(SzpontUI::ProfileRead *status) const;
    TerminalProfile read(SzpontUI::ProfileRead *status, TerminalMerge &recovery, std::string &error) const;
    void refresh();
    bool prepare(const TerminalProfile &profile, const TerminalProfile &base,
                 TerminalMerge &merge, std::string &error) const;
    using Stage = std::function<bool(const std::string &target, int staged_fd)>;
    static bool prepare_disk(const TerminalProfile &draft, const TerminalProfile &base,
                             TerminalMerge &merge, std::string &error);
    // Retry only a recorded standalone operation, never an editor's stale draft.
    static SzpontUI::ProfileSave recover(TerminalMerge &merge, std::string &error, TerminalProfile &published);
    static SzpontUI::ProfileSave publish(const TerminalProfile &draft, const TerminalProfile &base,
                                        std::string &error, TerminalMerge &merge, Stage stage, TerminalProfile &published);
    SzpontUI::ProfileSave save(const TerminalProfile &profile, const TerminalProfile &base,
                              std::string &error, TerminalMerge &merge, Stage stage = {});
    SzpontUI::ProfileSave save(const TerminalProfile &profile, const TerminalProfile &expected,
                               std::string &error);
    SzpontUI::Signal<> changed;

private:
    TerminalProfiles();
    static SzpontUI::ProfileSave transact(TerminalProfile draft, TerminalProfile base, std::string &error,
                                         TerminalMerge &merge, Stage stage, TerminalProfile &published, bool recovery);
    static bool merge_disk(const TerminalProfile &profile, const TerminalProfile &base,
                           const TerminalProfile &disk, TerminalMerge &merge, std::string &error);
    void install(TerminalProfile profile, bool notify);
    TerminalProfile profile_, runtime_;
    TerminalMerge retry_;
};

} // namespace SzpontTerminal
