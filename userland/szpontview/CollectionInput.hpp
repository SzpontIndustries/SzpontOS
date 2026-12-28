#pragma once

#include "ViewerLocale.hpp"

#include "PortableCollection.hpp"
#include <SzpontUI/Widgets/Controls.hpp>
#include <memory>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <unistd.h>

namespace SzpontView {

struct CollectionInput {
    static constexpr size_t max_records = 4096, max_path = 4095, max_bytes = 512 * 1024;
    struct Source {
        SzpontUI::FilePicker::OpenFile file;
        bool manifest;
    };
    std::vector<Source> sources;
    struct Record {
        std::string path;
        Message error;
        // Expanded rows retain the manifest slot, even for repeated folders.
        size_t source{};
        bool folder{}, retry{};
        file_version_t parent{}, image{};
        size_t origin{};

        // Keep a single report line per record without splitting UTF-8 sequences.
        std::string display_path() const {
            std::string label;
            for (unsigned char c : path) {
                if (c == '\n') label += "\\n";
                else if (c == '\\') label += "\\\\";
                else if (c < 32 || c == 127) label += '?';
                else label += c;
            }
            return label;
        }
    };
    std::vector<Record> records;
    std::shared_ptr<PortableCollection> base;
    size_t bytes{}; // One path budget across all manifests and explicit images.
    bool truncated{};

    // Native sessions store an absolute, length-prefixed path followed by
    // version metadata. Never scan past the checksummed core into edit data.
    static bool read_saved_path(const std::string &bytes, size_t &pos, size_t end, std::string &path) {
        uint32_t length;
        if (end > bytes.size() || pos > end || end - pos < sizeof length) return false;
        memcpy(&length, bytes.data() + pos, sizeof length);
        pos += sizeof length;
        if (!length || length > max_path || length > end - pos || bytes[pos] != '/' ||
            memchr(bytes.data() + pos, 0, length)) return false;
        path.assign(bytes, pos, length);
        pos += length;
        return true;
    }

    // Bound even rejected records. Drain a long name up to its delimiter,
    // never interpreting its suffix as an independent path.
    void read_from(int fd) {
        char block[4096];
        std::string path;
        const size_t first = records.size();
        bool overflow = false;
        auto reject = [&](Message reason) {
            records.push_back({std::move(path), std::move(reason)});
        };
        for (;;) {
            ssize_t n = ::read(fd, block, sizeof block);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return reject(tr("List read failed: ") + viewer_error(errno));
            if (!n) {
                if (!path.empty()) reject(tr("Incomplete record: missing final NUL"));
                else if (records.size() == first) reject(tr("Empty image list"));
                return;
            }
            for (ssize_t i = 0; i < n; ++i) {
                if (records.size() == max_records) {
                    truncated = true;
                    return reject(tr("4096 record limit exceeded; rest omitted"));
                }
                if (block[i]) {
                    if (bytes == max_bytes) {
                        truncated = true;
                        return reject(tr("512 KiB path limit exceeded; rest omitted"));
                    }
                    ++bytes;
                    if (path.size() == max_path) overflow = true;
                    else path += block[i];
                } else {
                    if (overflow) reject(tr("Path exceeds 4095 bytes"));
                    else if (path.empty()) reject(tr("Empty path"));
                    else records.push_back({std::move(path), {}});
                    path.clear();
                    overflow = false;
                }
            }
        }
    }
};

} // namespace SzpontView
