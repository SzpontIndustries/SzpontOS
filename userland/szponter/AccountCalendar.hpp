#pragma once

#include "Locale.hpp"
#include "../lib/libszpontui/src/Widgets/PickerTimeZone.hpp"

namespace Szponter {

// Copies share immutable TZif data. A worker keeps its own snapshot even
// while the window switches to a new account setting.
struct AccountCalendar {
    std::string name;
    std::shared_ptr<const SzpontUI::PickerTimeZone> zone;

    bool current() const {
        return name == SzpontUI::ThemeManager::instance().region()->timezone;
    }

    bool refresh() {
        if (zone && current()) return false;
        name = SzpontUI::ThemeManager::instance().region()->timezone;
        zone = SzpontUI::PickerTimeZone::load(name);
        return true;
    }

    std::string display(time_t stamp) const {
        auto text = zone ? zone->format(stamp) : std::string{};
        return text.empty() ? "Unix: " + std::to_string(stamp) : text;
    }
};

} // namespace Szponter
