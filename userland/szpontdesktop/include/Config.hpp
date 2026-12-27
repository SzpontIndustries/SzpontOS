#pragma once

#include <string>
#include <vector>

namespace SzpontUI { struct Appearance; }

namespace SzpontDesktop {

// An empty selection removes the account override. Keep every occurrence as
// the edit token so unrelated desktop settings can change concurrently.
struct TerminalChoice {
    static constexpr size_t limit = 32768;
    std::vector<std::string> records;
    static std::vector<std::string> installed();
    static bool available(const std::string &path);
    bool parse(const std::string &text, std::string *remaining = nullptr);
    bool update(const std::string &text, const std::string &selection, std::string &result) const;
};

struct DesktopConfig {
    std::string wallpaper{"auto"};
    std::string terminal{"/usr/bin/szponterm"};
    std::string taskbar_align{"center"};
    int panel_height{48};
    std::vector<std::string> pinned_apps{"szponter", "szponterm", "szpontview", "szpontedit", "szpontsettings"};
    std::vector<std::string> autostart;
    int window_radius{8};
    int border_width{1};

    bool operator==(const DesktopConfig &other) const;
    void apply(const SzpontUI::Appearance &appearance, bool explicit_alignment = true);
    // Session defaults, before the desktop applies the live Appearance profile.
    static DesktopConfig load();
    // Read only the named file over the built-in defaults.
    static DesktopConfig load(const std::string &path);
};

// Capture the account paths before starting any background reads.
class ConfigSources {
public:
    ConfigSources();
    int watch() const;
    static bool invalidated(int fd);
    bool read(DesktopConfig &out, bool *explicit_alignment = nullptr) const;
private:
    std::string directory_;
};

} // namespace SzpontDesktop
