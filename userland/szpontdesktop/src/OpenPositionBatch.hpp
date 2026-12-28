#pragma once

#include "DocumentLaunch.hpp"
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <set>
#include <sys/mman.h>
#include <tuple>
#include <unistd.h>

namespace SzpontDesktop {

// Mirror SzpontEdit FileList: repeated identities cost records, not tabs.
class OpenPositionBatch {
    std::set<std::tuple<unsigned long, unsigned long, unsigned long>> tabs;
    size_t records{}, bytes{};
    bool versioned{};

public:
    static constexpr size_t max_records = 4096, max_bytes = 512 * 1024;

    bool add(const std::string &path, const file_version_t &version, size_t line, size_t column,
             std::string_view encoding = {}, std::string *stream = nullptr, bool pinned = false) {
        const bool extended = pinned || !encoding.empty();
        if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX || path.find('\0') != path.npos ||
            !version.filesystem || !line || !column || line > LONG_MAX || column > LONG_MAX ||
            (!encoding.empty() && !DocumentLaunch::position_encoding(encoding)) ||
            (records && versioned != extended)) {
            errno = EINVAL;
            return false;
        }
        auto row = std::to_string(line), col = std::to_string(column);
        const size_t size = path.size() + row.size() + col.size() + 3 +
            (extended ? encoding.size() + 66 + (records ? 0 : DocumentLaunch::position_header.size()) : 0);
        auto key = std::make_tuple(version.filesystem, version.inode, version.generation);
        if (records == max_records || size > max_bytes - bytes || (tabs.size() == 512 && !tabs.count(key))) {
            errno = E2BIG;
            return false;
        }
        tabs.insert(key);
        versioned = extended;
        ++records;
        bytes += size;
        if (stream) {
            if (versioned && records == 1) stream->append(DocumentLaunch::position_header);
            stream->append(path).append(1, '\0').append(row).append(1, '\0').append(col).append(1, '\0');
            if (versioned) {
                stream->append(encoding).push_back(':');
                for (auto word : {version.filesystem, version.inode, version.generation, version.changes})
                    DocumentLaunch::append_word(*stream, word);
                stream->push_back('\0');
            }
        }
        return true;
    }

    // Stage before fork: a pipe can fill before the exec receipt arrives.
    static int input(const std::vector<DocumentLaunch::File> &files) {
        OpenPositionBatch batch;
        std::string data;
        for (const auto &file : files)
            if (!batch.add(file.path, file.version, file.line, file.column, file.encoding, &data, file.versioned_position)) return -1;
        return sealed_input("szpontedit-positions", data);
    }

    static int sealed_input(const char *name, std::string_view data) {
        int fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (fd < 0) return -1;
        if (fd <= STDERR_FILENO) {
            int copy = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            int error = errno;
            close(fd);
            if (copy < 0) { errno = error; return -1; }
            fd = copy;
        }
        auto fail = [&](int error) { close(fd); errno = error; return -1; };
        for (size_t offset = 0; offset < data.size();) {
            ssize_t n = write(fd, data.data() + offset, data.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return fail(n ? errno : ENOSPC);
            offset += n;
        }
        // dup2 preserves the writable open description. Freeze the complete
        // stream before inheritance, including its length and final NUL.
        constexpr unsigned long seals = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
        if (fcntl(fd, F_ADD_SEALS, seals) < 0 || lseek(fd, 0, SEEK_SET) < 0) return fail(errno);
        return fd;
    }
};

} // namespace SzpontDesktop
