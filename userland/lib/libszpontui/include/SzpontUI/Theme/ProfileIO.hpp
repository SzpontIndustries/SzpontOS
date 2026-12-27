#pragma once

#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontUI/Core/FileSync.hpp>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sys/file.h>

namespace SzpontUI::ProfileIO {

using Entries = std::map<std::string, std::string>;
std::string trim(const std::string &text);
std::string profile_directory();
bool read_ini(const std::string &path, Entries &entries);
bool integer(const std::string &value, int minimum, int maximum, int &out);
bool make_directory(const std::string &path);

template<typename Profile, typename Load>
Profile read_profile(const std::string &name, const Profile &fallback, Load load) {
    auto dir = profile_directory();
    if (dir.empty() || name.empty() || name.find('/') != std::string::npos) return {};
    int lock = open((dir + "/." + name + ".lock").c_str(), O_RDONLY | O_CLOEXEC);
    if (lock < 0 && errno != ENOENT) return fallback;
    Profile profile;
    bool ok = (lock < 0 || flock(lock, LOCK_SH) == 0) && load(dir + "/" + name + ".conf", profile);
    if (lock >= 0) close(lock);
    return ok ? profile : fallback;
}

// Compare and publish under one lock. Signal subscribers may take a shared
// lock themselves, so return the published snapshot before notifying them.
template<typename Profile, typename Load, typename Prepare, typename Write>
ProfileSave update_profile(const std::string &name, Profile &published, Load load, Prepare prepare,
                           Write write, std::string &error, const BeforePublish &before = {}) {
    auto dir = profile_directory();
    if (name.empty() || name.find('/') != std::string::npos || !make_directory(dir)) {
        error = "The profile folder is unavailable or read-only.";
        return ProfileSave::Failed;
    }
    auto base = dir + "/." + name;
    int lock = open((base + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX) != 0) {
        if (lock >= 0) close(lock);
        error = "The profile could not be locked for writing.";
        return ProfileSave::Failed;
    }
    const auto target = dir + "/" + name + ".conf";
    Profile current;
    if (!load(target, current)) {
        close(lock);
        error = "Cannot read a valid " + name + ".conf.";
        return ProfileSave::Failed;
    }
    auto result = prepare(current);
    if (result != ProfileSave::Saved) {
        close(lock);
        return result;
    }

    auto temp = base + "-XXXXXX";
    int fd = mkstemp(temp.data());
    bool ok = false;
    if (fd >= 0) {
        if (FILE *file = fdopen(fd, "w")) {
            ok = write(file) && fflush(file) == 0 && !ferror(file) && fsync(fd) == 0;
            if (ok && before) ok = before(target, fd);
            ok = fclose(file) == 0 && ok;
        } else {
            close(fd);
        }
        if (ok) ok = rename(temp.c_str(), target.c_str()) == 0;
        if (!ok) unlink(temp.c_str());
    }
    if (!ok) {
        close(lock);
        error = "Could not save " + name + ".conf.";
        return ProfileSave::Failed;
    }
    if (!sync_parent_directory(target)) {
        // The rename is visible even if sync fails. Keep the validated draft
        // as a fallback if the filesystem also fails the readback.
        Profile actual;
        if (load(target, actual)) published = std::move(actual);
        close(lock);
        error = "Applied. Disk durability unconfirmed.";
        return ProfileSave::PublishedUnsynced;
    }
    close(lock);
    error.clear();
    return ProfileSave::Saved;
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
