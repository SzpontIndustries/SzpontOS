#pragma once

#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontUI/Core/FileSync.hpp>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sys/file.h>
#include <type_traits>

namespace SzpontUI::ProfileIO {

using Entries = std::map<std::string, std::string>;
std::string trim(const std::string &text);
std::string profile_directory();
bool read_ini(const std::string &path, Entries &entries);
bool read_ini(int fd, Entries &entries);
bool integer(const std::string &value, int minimum, int maximum, int &out);
bool make_directory(const std::string &path);

// A missing name is a version too. The account coordinator always lives under
// HOME, even when the files it publishes are in a different XDG directory.
class CommittedRead {
public:
    using Versions = std::array<file_version_t, 6>;
    CommittedRead() = default;
    CommittedRead(const CommittedRead &) = delete;
    CommittedRead &operator=(const CommittedRead &) = delete;
    ~CommittedRead() { if (lock_ >= 0) close(lock_); }
    bool begin();
    bool stable() const;
    const Versions &versions() const { return versions_; }
    bool matches(const Versions &other) const;
private:
    bool sample(Versions &out) const;
    std::string dir_, coordinator_;
    int lock_{-1};
    Versions versions_{};
};

class ProfileFile {
public:
    explicit ProfileFile(const std::string &name);
    ~ProfileFile();
    ProfileFile(const ProfileFile &) = delete;
    ProfileFile &operator=(const ProfileFile &) = delete;
    ProfileRead open_locked(bool writing);
    ProfileRead snapshot(const std::function<bool(int, const std::string &)> &load);
    ProfileSave publish(const std::function<bool(FILE *)> &write, const BeforePublish &before,
                        std::string &error);
    ProfileSave publish(const std::function<bool(FILE *)> &write, const BeforePublish &before,
                        std::string &error, const std::function<bool(int, const std::string &)> &validate);

private:
    bool attached() const;
    enum class Placement { Original, Installed, Conflict, Unknown };
    Placement observe(const std::string &temp, const file_version_t &source,
                      file_version_t &parent, unsigned long &epoch) const;
    ProfileSave commit(const std::string &temp, const file_version_t &source, std::string &error);
    std::string dir_, name_, path_;
    int directory_{-1}, lock_{-1};
    file_version_t parent_{}, base_{};
};

template<typename Profile, typename Load>
auto reader(Profile &out, Load load) {
    return [&out, load](int fd, const std::string &path) mutable {
        if constexpr (std::is_invocable_v<Load, int, Profile &>) return load(fd, out);
        else return load(path, out); // Existing bookmark readers use a path.
    };
}

template<typename Profile, typename Load>
ProfileRead snapshot(ProfileFile &file, Profile &out, Load load) {
    return file.snapshot(reader(out, load));
}

template<typename Profile, typename Load>
Profile read_profile(const std::string &name, const Profile &fallback, Load load,
                     ProfileRead *status = nullptr) {
    ProfileFile file(name);
    Profile profile{};
    auto state = file.open_locked(false);
    if (state == ProfileRead::Loaded) state = snapshot(file, profile, load);
    if (status) *status = state;
    if (state == ProfileRead::Missing) return {};
    return state == ProfileRead::Loaded ? profile : fallback;
}

// Release the lock before notifying subscribers, who may read the profile again.
template<typename Profile, typename Load, typename Prepare, typename Write>
ProfileSave update_profile(const std::string &name, Profile &published, Load load, Prepare prepare,
                           Write write, std::string &error, const BeforePublish &before = {}) {
    ProfileFile file(name);
    Profile current{};
    auto state = file.open_locked(true);
    if (state == ProfileRead::Loaded) state = snapshot(file, current, load);
    if (state == ProfileRead::Conflict) {
        error = "The profile changed during loading. Retry saving.";
        return ProfileSave::Conflict;
    }
    if (state == ProfileRead::Unreadable) {
        error = "Cannot lock or read a valid " + name + ".conf.";
        return ProfileSave::Failed;
    }
    auto result = prepare(current);
    if (result != ProfileSave::Saved) return result;
    // Decode the exact version we are about to install. A later path lookup
    // could instead return another writer's profile or a missing-file default.
    Profile actual{};
    result = file.publish(write, before, error, reader(actual, load));
    if (result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced)
        published = std::move(actual);
    return result;
}

template<typename Profile, typename Load, typename Write>
ProfileSave publish_profile(const std::string &name, const Profile &expected, Profile &published,
                            Load load, Write write, std::string &error, const char *conflict) {
    return update_profile(name, published, load, [&](const Profile &current) {
        if (current == expected) return ProfileSave::Saved;
        error = conflict;
        return ProfileSave::Conflict;
    }, write, error);
}

} // namespace SzpontUI::ProfileIO
