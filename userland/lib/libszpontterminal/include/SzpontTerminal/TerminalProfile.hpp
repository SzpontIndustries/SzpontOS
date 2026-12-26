#pragma once

#include <SzpontUI/Theme/Theme.hpp>

namespace SzpontTerminal {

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

class TerminalProfiles {
public:
    static TerminalProfiles &instance();
    const TerminalProfile &current() const { return profile_; }
    TerminalProfile read() const;
    void refresh();
    SzpontUI::ProfileSave save(const TerminalProfile &profile, const TerminalProfile &expected,
                               std::string &error);
    SzpontUI::Signal<> changed;

private:
    TerminalProfiles();
    TerminalProfile profile_;
};

} // namespace SzpontTerminal
