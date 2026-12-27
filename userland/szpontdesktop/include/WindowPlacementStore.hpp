#pragma once

#include "WindowManager.hpp"
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <atomic>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

class WindowPlacementStore {
public:
    static constexpr int slots = 16;
    struct Record {
        std::string app;
        int slot;
        Placement placement;
        SzpontUI::Rect floating, area;
    };

    static bool valid_id(const std::string &id) {
        return !id.empty() && id.size() <= 255 &&
            std::none_of(id.begin(), id.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }

    WindowPlacementStore() {
        if (attached()) records_ = SzpontUI::ProfileIO::read_profile<List>(name, {}, load);
    }

    ~WindowPlacementStore() {
        if (running_) collect();
        if (!pending_.empty()) publish(pending_);
    }

    const Record *find(const std::string &app, int slot) const {
        for (const auto &row : records_) if (row.slot == slot && row.app == app) return &row;
        return nullptr;
    }

    void remember(const Record &row) {
        auto old = find(row.app, row.slot);
        if (old && old->floating == row.floating && old->area == row.area && old->placement == row.placement) return;
        put(records_, row);
        put(pending_, row);
        failures_ = 0;
    }

    // Called by the desktop timer. The worker owns only its frozen batch;
    // it never follows ClientWindow pointers or uses the display connection.
    void flush() {
        if (running_ && !done_) return;
        if (running_) collect();
        if (pending_.empty() || failures_ >= 3) return;
        batch_.swap(pending_);
        done_ = false;
        running_ = !pthread_create(&worker_, nullptr, [](void *arg) -> void * {
            auto &store = *static_cast<WindowPlacementStore *>(arg);
            store.success_ = store.publish(store.batch_);
            store.done_ = true;
            return nullptr;
        }, this);
        if (!running_) {
            pending_.swap(batch_);
            ++failures_;
        }
    }

private:
    using List = std::vector<Record>;
    static constexpr size_t limit = 128;
    static constexpr const char *name = "window-placement";
    const std::string home_ = getenv("HOME") ? getenv("HOME") : "";
    const std::string directory_ = SzpontUI::ProfileIO::profile_directory();
    List records_, pending_, batch_;
    pthread_t worker_{};
    std::atomic<bool> done_{};
    bool running_{}, success_{};
    unsigned failures_{};

    bool attached() const {
        const char *home = getenv("HOME");
        if (!home || home_ != home || home_.empty() || home_[0] != '/' || directory_.find(home_ + "/") != 0 ||
            directory_.find("/../") != std::string::npos || directory_ != SzpontUI::ProfileIO::profile_directory())
            return false;
        for (size_t end = home_.size();; end = directory_.find('/', end + 1)) {
            struct stat st{};
            if (lstat(directory_.substr(0, end).c_str(), &st)) return end != home_.size() && errno == ENOENT;
            if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid()) return false;
            if (end == std::string::npos) return true;
        }
    }

    static void put(List &list, const Record &row) {
        auto it = std::find_if(list.begin(), list.end(), [&](const Record &other) {
            return row.slot == other.slot && row.app == other.app;
        });
        if (it != list.end()) list.erase(it);
        else if (list.size() == limit) list.erase(list.begin());
        list.push_back(row);
    }

    static bool load(int fd, List &rows) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || st.st_size < 0 || st.st_size > off_t(320 * limit)) return false;
        std::string data(st.st_size, '\0');
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        // Versioned rows: fixed numeric prefix, then the literal WM_CLASS
        // (including spaces). Ignore damaged rows without losing other apps.
        for (size_t pos = 0; pos < data.size();) {
            const auto end = data.find('\n', pos);
            if (end == std::string::npos) break;
            auto start = pos;
            pos = end + 1;
            if (end - start > 319 || data.compare(start, 3, "v1 ")) continue;
            start += 3;
            auto number = [&](int &out, int min = 0, int max = UINT16_MAX) {
                auto sep = data.find(' ', start);
                if (sep >= end || sep - start > 5 ||
                    !SzpontUI::ProfileIO::integer(data.substr(start, sep - start), min, max, out)) return false;
                start = sep + 1;
                return true;
            };
            Record row{};
            int state;
            auto &r = row.floating, &a = row.area;
            if (!number(row.slot, 0, slots - 1) || !number(state, 0, int(Placement::Maximized)) ||
                !number(r.x) || !number(r.y) || !number(r.width, 1) || !number(r.height, 1) ||
                !number(a.x) || !number(a.y) || !number(a.width, 1) || !number(a.height, 1) ||
                a.right() > UINT16_MAX || a.bottom() > UINT16_MAX) continue;
            row.app = data.substr(start, end - start);
            row.placement = static_cast<Placement>(state);
            if (valid_id(row.app)) put(rows, row);
        }
        return true;
    }

    bool publish(const List &edits) const try {
        using namespace SzpontUI;
        if (!attached()) return false;
        List merged;
        std::string error;
        auto result = ProfileIO::update_profile(name, merged, load, [&](List &latest) {
            for (const auto &row : edits) put(latest, row);
            merged = std::move(latest);
            return ProfileSave::Saved;
        }, [&](FILE *out) {
            for (const auto &row : merged) {
                const auto &r = row.floating, &a = row.area;
                if (fprintf(out, "v1 %d %d %d %d %d %d %d %d %d %d %s\n", row.slot, int(row.placement),
                            r.x, r.y, r.width, r.height, a.x, a.y, a.width, a.height, row.app.c_str()) < 0)
                    return false;
            }
            return true;
        }, error, [&](const std::string &path, int) {
            return attached() && path == directory_ + "/window-placement.conf";
        });
        return result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced;
    } catch (const std::bad_alloc &) {
        return false;
    }

    void collect() {
        pthread_join(worker_, nullptr);
        running_ = false;
        if (!success_) {
            ++failures_;
            for (const auto &row : pending_) put(batch_, row);
            pending_.swap(batch_);
        } else failures_ = 0;
        batch_.clear();
    }
};

} // namespace SzpontDesktop
