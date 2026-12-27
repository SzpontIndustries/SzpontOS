#pragma once

#include "ClosedTabHistory.hpp"

namespace SzponTerm {

// The tab ID is the ID of its first saved leaf, even when that leaf is
// missing. The source bytes pin the topology, split ratios and selection.
struct SessionRestoreJournal {
    enum class State : uint8_t { Waiting, Starting, Confirmed, Skipped, Rejected, Failed, Ended };
    enum class WindowState : uint8_t { Waiting, Creating, Open, Failed, Closed };
    struct Pane {
        uint64_t tab{}, id{};
        State state{};
        std::string folder, detail;
        file_version_t identity{};
    };
    struct Window {
        uint64_t id{};
        WindowState state{};
        std::vector<Pane> panes;
    };

    std::string key, source; // Empty key identifies the automatic layout.
    std::vector<Window> windows;

    Pane *find(uint64_t window, uint64_t pane) {
        for (auto &w : windows) if (w.id == window)
            for (auto &p : w.panes) if (p.id == pane) return &p;
        return nullptr;
    }

    static constexpr size_t limit(size_t profile_limit) {
        return profile_limit + 128 + max_tabs * (64 + 2 * max_name);
    }

    std::string encode() const {
        std::string bytes = "SZR1";
        auto put = [&](uint64_t value, unsigned count) {
            for (unsigned i = 0; i < count; ++i) bytes.push_back(char(value >> (8 * i)));
        };
        auto text = [&](const std::string &value, unsigned count) {
            put(value.size(), count);
            bytes += value;
        };
        text(key, 1);
        text(source, 4);
        put(windows.size(), 1);
        for (const auto &w : windows) {
            put(w.id, 8);
            put(uint8_t(w.state), 1);
            put(w.panes.size(), 1);
            for (const auto &p : w.panes) {
                put(p.tab, 8);
                put(p.id, 8);
                put(uint8_t(p.state), 1);
                text(p.detail, 1);
                text(p.folder, 1);
                if (!p.folder.empty()) for (auto field : {p.identity.filesystem, p.identity.inode, p.identity.generation})
                    put(field, 8);
            }
        }
        return bytes;
    }

    bool decode(const std::string &bytes, size_t profile_limit) {
        if (bytes.compare(0, 4, "SZR1") || bytes.size() > limit(profile_limit)) return false;
        size_t pos = 4;
        bool valid = true;
        auto get = [&](unsigned count) -> uint64_t {
            if (!valid || count > bytes.size() - pos) { valid = false; return 0; }
            uint64_t value = 0;
            for (unsigned i = 0; i < count; ++i) value |= uint64_t(uint8_t(bytes[pos++])) << (8 * i);
            return value;
        };
        auto text = [&](std::string &value, unsigned count, size_t cap) {
            size_t n = get(count);
            if (!valid || n > cap || n > bytes.size() - pos) { valid = false; return; }
            value.assign(bytes, pos, n);
            pos += n;
        };
        SessionRestoreJournal out;
        text(out.key, 1, 64);
        text(out.source, 4, profile_limit);
        size_t windows_count = get(1), total = 0;
        if (!windows_count || windows_count > max_tabs || !valid_name(out.key)) return false;
        for (size_t i = 0; i < windows_count; ++i) {
            Window w;
            w.id = get(8);
            auto state = get(1);
            size_t panes = get(1);
            total += panes;
            if (!w.id || state > uint8_t(WindowState::Closed) || !panes || total > max_tabs) return false;
            w.state = WindowState(state);
            for (size_t j = 0; j < panes; ++j) {
                Pane p;
                p.tab = get(8);
                p.id = get(8);
                state = get(1);
                if (!p.tab || !p.id || state > uint8_t(State::Ended)) return false;
                p.state = State(state);
                text(p.detail, 1, max_name);
                text(p.folder, 1, max_name);
                if (!valid_name(p.detail) || p.folder.find('\0') != std::string::npos) return false;
                if (!p.folder.empty()) {
                    p.identity.filesystem = get(8);
                    p.identity.inode = get(8);
                    p.identity.generation = get(8);
                    if (p.folder.front() != '/' || !p.identity.filesystem || !p.identity.generation) return false;
                }
                w.panes.push_back(std::move(p));
            }
            out.windows.push_back(std::move(w));
        }
        if (!valid || pos != bytes.size()) return false;
        *this = std::move(out);
        return true;
    }
};

} // namespace SzponTerm
