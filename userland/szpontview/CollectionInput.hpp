#pragma once

#include "PortableCollection.hpp"
#include <memory>

#include <cerrno>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <unistd.h>

namespace SzpontView {

struct CollectionInput {
    static constexpr size_t max_records = 4096, max_path = 4095, max_bytes = 512 * 1024;
    struct Record {
        std::string path, error;
    };
    std::vector<Record> records;
    std::shared_ptr<PortableCollection> base;

    // Bound even rejected records. Drain a long name up to its delimiter,
    // never interpreting its suffix as an independent path.
    void read_from(int fd) {
        char block[4096];
        std::string path;
        size_t bytes = 0;
        bool overflow = false;
        auto reject = [&](std::string reason) {
            records.push_back({std::move(path), std::move(reason)});
        };
        for (;;) {
            ssize_t n = ::read(fd, block, sizeof block);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return reject(std::string("List read failed: ") + strerror(errno));
            if (!n) {
                if (!path.empty()) reject("Incomplete record: missing final NUL");
                else if (records.empty()) reject("Empty image list");
                return;
            }
            for (ssize_t i = 0; i < n; ++i) {
                if (records.size() == max_records) return reject("4096 record limit exceeded; rest omitted");
                if (block[i]) {
                    if (bytes == max_bytes) return reject("512 KiB path limit exceeded; rest omitted");
                    ++bytes;
                    if (path.size() == max_path) overflow = true;
                    else path += block[i];
                } else {
                    if (overflow) reject("Path exceeds 4095 bytes");
                    else if (path.empty()) reject("Empty path");
                    else records.push_back({std::move(path), {}});
                    path.clear();
                    overflow = false;
                }
            }
        }
    }
};

} // namespace SzpontView
