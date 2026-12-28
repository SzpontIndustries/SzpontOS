#pragma once

#include <ClipboardPins.hpp>
#include <SzpontSession/SettingsJournal.hpp>

namespace SettingsTransfer::Snippets {
using Pins = SzpontDesktop::ClipboardPins;
using Merge = SzpontDesktop::ClipboardPinMerge;
using Entry = SzpontDesktop::ClipboardEntry;
using Section = Pins::List;
inline constexpr std::string_view header = "SzpontClipboard/1\n";
inline constexpr size_t limit = header.size() + sizeof(uint32_t) + Pins::max_record;
inline constexpr uid_t portable_owner = uid_t(-1);

inline std::string encode(const Section &entries) {
    if (entries.empty() || !Pins::fits(entries)) return {};
    auto record = Pins::encode(entries, portable_owner);
    Section checked;
    if (!Pins::decode_record(record, checked, portable_owner, false) || checked != entries) return {};
    std::string bytes(header);
    uint32_t size = record.size();
    bytes.append(reinterpret_cast<const char *>(&size), sizeof(size));
    return bytes + record;
}

inline bool consume(std::string_view &tail, Section &out) {
    out.clear();
    if (tail.substr(0, header.size()) != header) return true;
    tail.remove_prefix(header.size());
    uint32_t size;
    if (tail.size() < sizeof(size)) return false;
    memcpy(&size, tail.data(), sizeof(size));
    tail.remove_prefix(sizeof(size));
    if (size > tail.size() || !Pins::decode_record(tail.substr(0, size), out, portable_owner, false) ||
        out.empty()) return false;
    tail.remove_prefix(size);
    return true;
}

struct Snapshot {
    Section entries;
    std::string directory;
    file_version_t parent{}, revision{};
    std::string path() const { return directory + "/" + Pins::profile_name() + ".conf"; }

    bool matches() const {
        file_version_t now{};
        return !directory.empty() && directory == SzpontUI::ProfileIO::profile_directory() &&
               !session_probe_name(directory.c_str(), &now) &&
               (!parent.filesystem || session_same_object(&parent, &now)) &&
               settings_matches(path().c_str(), &revision);
    }

    bool capture() {
        Pins load;
        load.directory = SzpontUI::ProfileIO::profile_directory();
        if (load.directory.empty() || !getenv("HOME") ||
            !settings_config_root(getenv("HOME"), load.directory.c_str(), SETTINGS_OPTIONAL) ||
            session_probe_name(load.directory.c_str(), &parent)) return false;
        load.run();
        if (load.result != Pins::State::Ready) return false;
        directory = load.directory;
        revision = load.revision;
        entries = std::move(load.entries);
        return matches();
    }
};

inline bool collision(const Entry &a, const Entry &b) {
    return a.key == b.key || a.name == b.name || a.text == b.text;
}

struct Plan {
    static constexpr int skip = -2, append = -1;
    Snapshot base;
    Section incoming;
    std::vector<int> targets;

    void choose(size_t row, int target) {
        if (target >= 0) for (int &old : targets) if (old == target) old = skip;
        targets[row] = target;
    }

    // Unselected local entries keep their relative order. The selected block
    // follows in backup order, independent of the order of button presses.
    bool result(Section &out, const std::vector<uint64_t> *keys = nullptr) const {
        if (targets.size() != incoming.size()) return false;
        Section retained, selected;
        for (size_t i = 0; i < base.entries.size(); ++i)
            if (std::find(targets.begin(), targets.end(), int(i)) == targets.end()) retained.push_back(base.entries[i]);
        for (size_t i = 0; i < targets.size(); ++i) {
            int target = targets[i];
            if (target == skip) continue;
            if (std::find(base.entries.begin(), base.entries.end(), incoming[i]) != base.entries.end()) return false;
            if (target != append && (size_t(target) >= base.entries.size() ||
                !collision(incoming[i], base.entries[target]))) return false;
            selected.push_back(incoming[i]);
        }
        if (selected.empty()) return false;
        // A shared key with two variants forks the imported version just as
        // in the desktop's Keep Both action. Never fork an identical pin.
        Merge merge;
        merge.compare({}, selected, retained);
        merge.reorder(true);
        out = std::move(retained);
        for (auto &entry : merge.selected()) {
            if (entry.key && Merge::position(out, entry.key) >= 0) continue;
            if (!entry.key) {
                uint64_t key;
                if (keys) {
                    if (out.size() >= keys->size()) return false;
                    key = (*keys)[out.size()];
                } else if (getentropy(&key, sizeof(key))) return false;
                entry.key = key | (uint64_t(1) << 63);
                if (Merge::position(out, entry.key) >= 0 || Merge::position(selected, entry.key) >= 0) return false;
            }
            out.push_back(std::move(entry));
        }
        if (keys) {
            if (keys->size() != out.size()) return false;
            for (size_t i = 0; i < out.size(); ++i) if (out[i].key != (*keys)[i]) return false;
        }
        return Pins::fits(out) && out != base.entries;
    }
};
} // namespace SettingsTransfer::Snippets
