#include "ImageViewerWindow.hpp"
#include "CollectionInput.hpp"
#include "ExportCapacity.hpp"
#include "SingleExportJournal.hpp"
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <tuple>
#include <unistd.h>
#include <zlib.h>
#include <X11/keysym.h>

namespace SzpontView {
using namespace SzpontUI;
namespace {
constexpr size_t max_bytes = CollectionInput::max_bytes, max_files = CollectionInput::max_records,
                 max_path = CollectionInput::max_path;
constexpr uint32_t format = 0x31575653; // SVW1, little-endian LP64
constexpr uint32_t edited_format = 0x32575653; // SVW2
constexpr uint32_t history_format = 0x33575653; // SVW3
constexpr size_t max_session = max_bytes + 8 + max_files * 1024; // one bounded branch per slot
constexpr size_t max_draft = max_bytes + 8 + max_files * 8192;

std::string profile_name() {
    return "szpontview-" + std::to_string(getuid());
}

constexpr int library_slots = 32;
constexpr int history_slots = 16; // Account-wide FIFO, each record <= max_named + 128.
constexpr int temporary_selection = -2; // -1 is the persistent resume list.
constexpr size_t name_limit = 80;

std::string slot_name(int slot) {
    return profile_name() + "-collection-" + std::to_string(slot);
}

bool valid_name(const std::string &name) {
    return !name.empty() && name.size() <= name_limit && name.front() != ' ' && name.back() != ' ' &&
           std::none_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

constexpr size_t max_named = max_session + name_limit + 9;

bool load_bytes(int fd, std::string &bytes, bool named = false, bool archive = false) {
    struct stat st{};
    if (fstat(fd, &st) || st.st_uid != getuid() || st.st_size < 0 ||
        (named && (st.st_nlink != 1 || (st.st_mode & 0077))))
        return false;
    // Retain the version of malformed slots for confirmed removal, without
    // allocating an unbounded payload or treating them as free space.
    if (!st.st_size || st.st_size > off_t(archive ? max_named + 128 : named ? max_named : max_session))
        return named && !archive;
    bytes.resize(st.st_size);
    for (size_t pos = 0; pos < bytes.size();) {
        ssize_t n = read(fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += n;
    }
    return true;
}

uint32_t checksum(const std::string &bytes, size_t length) {
    return crc32(0, reinterpret_cast<const Bytef *>(bytes.data()), length);
}

// SVC2 places the name + list checksum BEFORE the optional edit records.
// Even a torn final record must not invalidate the approved paths or name.
size_t core_size(const std::string &bytes, size_t start) {
    uint32_t size;
    if (bytes.size() - start < 8 || (bytes.compare(start, 4, "SVW2") && bytes.compare(start, 4, "SVW3"))) return 0;
    memcpy(&size, bytes.data() + start + 4, 4);
    return size >= 8 && size <= bytes.size() - start ? size : 0;
}

void wrap(std::string &bytes, const std::string &name) {
    size_t core = core_size(bytes, 0);
    bytes.insert(0, (core ? "SVC2" : "SVC1") + std::string(1, char(name.size())) + name);
    size_t end = core ? 5 + name.size() + core : bytes.size();
    auto crc = checksum(bytes, end);
    bytes.insert(end, reinterpret_cast<const char *>(&crc), sizeof crc);
}

bool unwrap(const std::string &bytes, std::string &name, std::string &payload) {
    bool edited = !bytes.compare(0, 4, "SVC2");
    if (bytes.size() < 9 || (!edited && bytes.compare(0, 4, "SVC1"))) return false;
    size_t length = uint8_t(bytes[4]);
    if (length > name_limit || length + 9 > bytes.size()) return false;
    size_t core = edited ? core_size(bytes, 5 + length) : bytes.size() - length - 9;
    if (!core || core > bytes.size() - length - 9) return false;
    size_t end = 5 + length + core;
    uint32_t crc;
    memcpy(&crc, bytes.data() + end, 4);
    if (crc != checksum(bytes, end)) return false;
    name.assign(bytes, 5, length);
    payload.assign(bytes, 5 + length, core);
    payload.append(bytes, end + 4);
    return name.empty() || valid_name(name);
}

bool valid_view(float zoom, double x, double y) {
    return zoom >= 1.0f / 16384 && zoom <= 10 && x >= -1000000 && x <= 1000000 &&
           y >= -1000000 && y <= 1000000;
}
bool same(const file_version_t &a, const file_version_t &b);
bool exact(const file_version_t &a, const file_version_t &b);
bool private_file(int fd);
} // namespace

// Store individual scalars, never struct stat padding or pixel buffers.
bool ImageViewerWindow::Session::encode(std::string &data, const Files *selection,
                                        const std::vector<uint32_t> *originals) const {
    static_assert(SessionEdit::record_size(SessionEdit::limit) <= 1024);
    const auto &files = selection ? *selection : this->files;
    if (files.size() > max_files || (!files.empty() && active >= files.size()) ||
        !valid_view(view.zoom, view.pan_x, view.pan_y)) return false;
    uint64_t nonce = lease;
    if (!nonce && (getentropy(&nonce, sizeof nonce) || !nonce)) return false;
    auto put = [&](const auto &value) {
        data.append(reinterpret_cast<const char *>(&value), sizeof value);
    };
    auto token = [&](file_version_t v) { put(v.filesystem); put(v.inode); put(v.generation); put(v.changes); };
    uint32_t edits = std::count_if(files.begin(), files.end(), [](const Entry &e) { return bool(e.edit); });
    data.clear();
    put(edits ? history_format : format);
    if (edits) { put(uint32_t{}); put(edits); }
    put(nonce); put(uint32_t(files.size())); put(uint32_t(active));
    put(uint8_t(view.fit)); put(view.zoom); put(view.pan_x); put(view.pan_y);
    std::string cwd;
    if (originals && originals->size() != files.size()) return false;
    size_t index = 0;
    for (const auto &entry : files) {
        auto path = entry.path;
        if (path.empty() || path.find('\0') != std::string::npos) return false;
        // Project records carry a single relative leaf and a content stamp;
        // device, inode and directory identities never travel between volumes.
        if (originals) {
            if (path.size() > NAME_MAX || path.find('/') != path.npos) return false;
            put(uint32_t(path.size())); data += path;
            put(entry.pinned.info.st_size); put((*originals)[index++]);
            if (data.size() > max_bytes - 4) return false;
            continue;
        }
        if (path.front() != '/') {
            if (cwd.empty()) {
                char buffer[max_path + 1];
                if (!getcwd(buffer, sizeof buffer)) return false;
                cwd = buffer;
                if (cwd != "/") cwd += '/';
            }
            path = cwd + path;
        }
        const auto &st = entry.pinned.info;
        if (path.size() > max_path || !entry.version.inode || !entry.parent.inode ||
            (!entry.version.filesystem && !S_ISREG(st.st_mode))) return false;
        put(uint32_t(path.size())); data += path;
        token(entry.version); token(entry.parent);
        put(st.st_mode); put(st.st_size); put(st.st_mtime); put(st.st_mtim.tv_nsec);
        put(st.st_ctime); put(st.st_ctim.tv_nsec);
        if (data.size() > max_bytes + (edits ? 8 : 0) - sizeof(uint32_t)) return false;
    }
    if (edits) {
        uint32_t size = data.size() + 4;
        memcpy(data.data() + 4, &size, 4);
    }
    const auto crc = checksum(data, data.size());
    put(crc);
    for (uint32_t i = 0; i < files.size(); ++i) {
        if (!files[i].edit) continue;
        auto edit = *files[i].edit;
        std::string record;
        if (!edit.record(record, false, crc, i, draft.record ? SessionEdit::full_limit : SessionEdit::limit)) return false;
        data += record;
    }
    return true;
}

bool ImageViewerWindow::Session::decode(const std::string &data, bool full, std::vector<uint32_t> *originals) {
    if (data.size() < sizeof(uint32_t) || data.size() > (full ? max_draft : max_session)) return false;
    const auto bound = full ? SessionEdit::full_limit : SessionEdit::limit;
    const bool history = !data.compare(0, 4, "SVW3");
    const bool edited = history || !data.compare(0, 4, "SVW2");
    size_t core = edited ? core_size(data, 0) : data.size();
    if (!core || core > max_bytes + (edited ? 8 : 0)) return false;
    size_t pos = 0, end = core - sizeof(uint32_t);
    uint32_t crc;
    memcpy(&crc, data.data() + end, sizeof crc);
    if (crc != checksum(data, end)) return false;
    auto get = [&](auto &value) {
        if (sizeof value > end - pos) return false;
        memcpy(&value, data.data() + pos, sizeof value);
        pos += sizeof value;
        return true;
    };
    auto token = [&](file_version_t &v) {
        return get(v.filesystem) && get(v.inode) && get(v.generation) && get(v.changes) && v.inode;
    };
    uint32_t magic, count, index, size, edits{};
    uint64_t nonce;
    uint8_t fit;
    if (!get(magic) || magic != (history ? history_format : edited ? edited_format : format) ||
        (edited && (!get(size) || size != core || !get(edits))) || !get(nonce) || !get(count) || count > max_files ||
        !get(index) || index >= std::max(count, 1u) || !get(fit) || fit > 1 || !get(view.zoom) ||
        !get(view.pan_x) || !get(view.pan_y) || !valid_view(view.zoom, view.pan_x, view.pan_y)) return false;
    lease = nonce;
    active = index;
    view.fit = fit;
    files.clear();
    files.resize(count);
    if (originals) originals->clear();
    for (auto &entry : files) {
        if (originals) {
            uint32_t length, digest;
            if (!get(length) || !length || length > NAME_MAX || length > end - pos) return false;
            entry.path.assign(data, pos, length);
            pos += length;
            if (entry.path.front() == '.' || entry.path.find('/') != entry.path.npos ||
                entry.path.find('\0') != entry.path.npos || !get(entry.pinned.info.st_size) ||
                entry.pinned.info.st_size <= 0 || !get(digest)) return false;
            originals->push_back(digest);
            continue;
        }
        if (!CollectionInput::read_saved_path(data, pos, end, entry.path)) return false;
        auto &st = entry.pinned.info;
        if (!token(entry.version) || !token(entry.parent) || !get(st.st_mode) || !get(st.st_size) ||
            !get(st.st_mtime) || !get(st.st_mtim.tv_nsec) || !get(st.st_ctime) || !get(st.st_ctim.tv_nsec) ||
            ((st.st_mode || !entry.version.filesystem) && !S_ISREG(st.st_mode))) return false;
        if (entry.version.filesystem) entry.pinned.version = entry.version;
        else {
            st.st_dev = entry.version.generation;
            st.st_ino = entry.version.inode;
        }
    }
    if (pos != end) return false;
    damaged_edits = edits > count;
    for (uint32_t n = 0; n < std::min(edits, count); ++n) {
        size_t length = Preset::record_size;
        if (history && core < data.size()) {
            const auto states = uint8_t(data[core]);
            if (!states || states > bound) { damaged_edits = true; break; }
            length = SessionEdit::record_size(states);
        }
        if (length > data.size() - core) { damaged_edits = true; break; }
        auto record = data.substr(core, length);
        core += length;
        SessionEdit edit;
        uint32_t slot{};
        bool valid;
        if (history) valid = edit.record(record, true, crc, slot, bound);
        else {
            Preset legacy;
            valid = legacy.record(record, true, crc, slot);
            if (valid) {
                edit.reference = legacy.reference;
                edit.frames = {Frame::original(legacy.reference), legacy.frame};
                edit.cursor = 1;
            }
        }
        if (!valid || slot >= count || files[slot].edit) {
            damaged_edits = true;
            continue;
        }
        files[slot].edit = std::make_shared<SessionEdit>(std::move(edit));
    }
    damaged_edits |= core != data.size();
    return true;
}

bool ImageViewerWindow::ProfileVersion::operator==(const ProfileVersion &other) const {
    return exact(token, other.token) && bytes == other.bytes;
}

// The catalog lock covers both the resume list and all named slots. There can
// be only one intent, so the prepared sibling needs no path from disk. A crash
// before intent publication leaves a reusable stage, never a pending save.
struct ImageViewerWindow::CollectionJournal {
    using File = ProfileIO::ProfileFile;
    const std::string root = ProfileIO::profile_directory();
    const std::string name = profile_name() + "-collections";
    const std::string stage = name + "-prepared";
    const std::string path = root + "/" + name + ".conf";
    File guard{name};
    std::optional<File> reader;
    file_version_t record{}, parent{}, base{}, prepared{};
    int32_t slot = -1;
    uint32_t clear{}, payload_crc{};

    bool history{};
    // SVT1 and SVH1 wrap the exact named profile, including optional edit records.
    // For history, the archive event fields hold a monotonic serial and save time.
    // The name remains in its original checksummed SVC envelope.
    struct Archive {
        int32_t source{-1};
        // SVH2 also binds pre-lineage snapshots (zero nonce) to the new
        // collection identity without rewriting their original edit records.
        uint64_t lineage{};
        file_version_t version{};
        NamedList row;
        std::string bytes;

        std::string encode(bool history = false) const {
            std::string data(history ? (lineage ? "SVH2" : "SVH1") : "SVT1");
            auto put = [&](auto v) { data.append(reinterpret_cast<const char *>(&v), sizeof v); };
            put(source); put(row.deletion); put(row.deleted_at);
            put(version.filesystem); put(version.inode); put(version.generation); put(version.changes);
            if (history && lineage) { put(uint64_t(getuid())); put(lineage); }
            data += bytes;
            put(checksum(data, data.size()));
            return data;
        }

        bool read(int fd, int index, bool history = false) {
            std::string data;
            if (!private_file(fd) || fversion(fd, &row.version) || !row.version.filesystem ||
                !load_bytes(fd, data, true, true) || data.size() <= encode().size()) return false;
            row.slot = index;
            size_t pos = 4;
            auto get = [&](auto &v) { memcpy(&v, data.data() + pos, sizeof v); pos += sizeof v; };
            get(source); get(row.deletion); get(row.deleted_at);
            get(version.filesystem); get(version.inode); get(version.generation); get(version.changes);
            if (history && !data.compare(0, 4, "SVH2")) {
                if (data.size() <= pos + 2 * sizeof(uint64_t) + 4) return false;
                uint64_t owner;
                get(owner); get(lineage);
                if (owner != getuid() || !lineage) return false;
            }
            bytes.assign(data, pos, data.size() - pos - 4);
            return source >= (history && lineage ? -1 : 0) && source < library_slots && row.deletion && row.deleted_at > 0 &&
                   version.filesystem && version.inode && bytes.size() <= max_named && data == encode(history);
        }
    };

    NamedList trash;
    // Compare the entire SVW stream, including edit records, independently
    // of the display name and its SVC checksum. Both envelopes are verified
    // before publication; CRC equality alone is not a content comparison.
    static bool same_snapshot(const std::string &a, const std::string &b) {
        if (a == b) return true;
        if (a.size() < 9 || b.size() < 9 || a.size() + uint8_t(b[4]) != b.size() + uint8_t(a[4])) return false;
        std::string label, left, right;
        return unwrap(a, label, left) && unwrap(b, label, right) && left == right;
    }

    std::string bin(int index) const {
        return profile_name() + (history ? "-version-" : "-trash-") + std::to_string(index);
    }

    int browse(ProfileTask &task) const {
        for (int i = 0; i < library_slots; ++i) {
            File file(bin(i));
            Archive item;
            auto state = file.open_locked(false);
            if (state == ProfileRead::Loaded)
                state = file.snapshot([&](int fd, const std::string &) { return item.read(fd, i); });
            if (state == ProfileRead::Missing) continue;
            if (state != ProfileRead::Loaded) { ++task.unreadable; continue; }
            auto &row = item.row;
            Session session;
            std::string payload;
            if (unwrap(item.bytes, row.name, payload) && !row.name.empty() && session.decode(payload)) {
                row.count = session.files.size();
                row.position = session.active;
            }
            file_version_t live{};
            row.source_present = !szpont_lversion((root + "/" + slot_name(item.source) + ".conf").c_str(), &live) &&
                                 exact(live, item.version);
            task.catalog.push_back(std::move(row));
        }
        std::sort(task.catalog.begin(), task.catalog.end(), [](const auto &a, const auto &b) {
            return a.deleted_at > b.deleted_at;
        });
        return 0;
    }

    int archive(ProfileTask &task, const ProfileVersion &original) {
        if (original.bytes.empty() || !original.token.filesystem) return EINVAL;
        int free = -1;
        NamedList oldest, duplicate;
        auto bytes = original.bytes;
        if (slot < 0) wrap(bytes, "Resume list");
        const auto lineage = history ? task.session->lease : 0;
        uint64_t newest = 0;
        for (int i = 0; i < (history ? history_slots : library_slots); ++i) {
            File file(bin(i));
            Archive item;
            auto state = file.open_locked(false);
            if (state == ProfileRead::Loaded)
                state = file.snapshot([&](int fd, const std::string &) { return item.read(fd, i, history); });
            if (state == ProfileRead::Missing && free < 0) free = i;
            if (history && state == ProfileRead::Loaded) {
                newest = std::max(newest, item.row.deletion);
                if (!oldest.deletion || item.row.deletion < oldest.deletion) oldest = item.row;
            }
            if (state != ProfileRead::Loaded ||
                (item.lineage && item.lineage != lineage)) continue;
            // A retry may reuse the same revision. A later return to the same
            // state must refresh its token and serial for journal replay.
            if (item.source == slot && exact(item.version, original.token) && item.bytes == bytes) {
                trash = item.row;
                return sync_parent_directory(path) ? 0 : EIO;
            }
            if (history && (item.source < 0) == (slot < 0) && same_snapshot(item.bytes, bytes)) duplicate = item.row;
        }
        if (duplicate.deletion) { oldest = duplicate; free = -1; }
        const bool rotate = history && free < 0;
        if (rotate) free = oldest.slot;
        if (free < 0) {
            task.message = history ? tr("Version archive unavailable") : tr("Trash full; permanently delete a trash entry first");
            return ENOSPC;
        }
        File file(bin(free));
        if (file.open_locked(true) != ProfileRead::Loaded) return EIO;
        auto state = file.snapshot([&](int fd, const std::string &) {
            Archive prior;
            return rotate && prior.read(fd, free, true) && exact(prior.row.version, oldest.version) &&
                   prior.row.deletion == oldest.deletion;
        });
        if (state != (rotate ? ProfileRead::Loaded : ProfileRead::Missing)) return EIO;
        Archive item;
        item.source = slot;
        item.lineage = lineage;
        item.version = original.token;
        item.bytes = std::move(bytes);
        item.row.deleted_at = time(nullptr);
        if (history) item.row.deletion = newest + 1;
        else if (getentropy(&item.row.deletion, sizeof item.row.deletion)) return EIO;
        if (item.row.deleted_at <= 0 || !item.row.deletion) return EIO;
        auto data = item.encode(history);
        auto result = file.publish([&](FILE *out) {
            return fwrite(data.data(), 1, data.size(), out) == data.size();
        }, {}, task.message, [&](int fd, const std::string &) {
            Archive check;
            if (!check.read(fd, free, history) || check.encode(history) != data) return false;
            trash = check.row;
            return true;
        });
        return result == ProfileSave::Saved ? 0 : EIO;
    }

    int read_archive(File &file, const NamedList &row, Archive &item, bool exclusive) const {
        if (row.slot < 0 || row.slot >= library_slots || !row.deletion) return EINVAL;
        if (file.open_locked(exclusive) != ProfileRead::Loaded || file.snapshot([&](int fd, const std::string &) {
                return item.read(fd, row.slot);
            }) != ProfileRead::Loaded || !exact(item.row.version, row.version) || item.row.deletion != row.deletion)
            return EEXIST;
        return 0;
    }

    int from_trash(ProfileTask &task) {
        trash = task.archived;
        File file(bin(trash.slot));
        Archive item;
        if (int error = read_archive(file, trash, item, true)) return error;
        if (task.operation == Library::Purge) {
            auto source = root + "/" + bin(trash.slot) + ".conf";
            for (int retry = 0; retry < 4; ++retry) {
                auto epoch = szpont_tree_epoch();
                if (szpont_lversion(root.c_str(), &parent)) return EIO;
                if (!szpont_publish_sibling(source.c_str(), nullptr, &trash.version, nullptr, &parent, epoch)) {
                    if (sync_parent_directory(source)) return 0;
                    task.message = tr("Trash entry removed; folder sync uncertain");
                    return EIO;
                }
                if (errno != EAGAIN) break;
            }
            return EIO;
        }
        std::string label, payload;
        auto &target = task.session->named;
        if (!valid_name(target.name) || !unwrap(item.bytes, label, payload) || label.empty() ||
            !task.session->decode(payload) || task.session->files.empty()) return EINVAL;
        if (target.name == label) task.candidate->bytes = std::move(item.bytes);
        else {
            wrap(payload, target.name);
            task.candidate->bytes = std::move(payload);
        }
        return 0;
    }

    // Fixed-width LP64 fields, no paths, image data or struct padding.
    std::string encode() const {
        std::string bytes(history ? "SVJ3" : trash.deletion ? "SVJ2" : "SVJ1");
        auto put = [&](const auto &v) { bytes.append(reinterpret_cast<const char *>(&v), sizeof v); };
        put(slot); put(clear); put(payload_crc);
        for (auto v : {parent, base, prepared}) {
            put(v.filesystem); put(v.inode); put(v.generation); put(v.changes);
        }
        if (trash.deletion) {
            put(trash.slot); put(trash.deletion);
            auto v = trash.version;
            put(v.filesystem); put(v.inode); put(v.generation); put(v.changes);
        }
        put(checksum(bytes, bytes.size()));
        return bytes;
    }

    bool decode(int fd) {
        std::string bytes;
        if (!private_file(fd) || fversion(fd, &record) || !record.filesystem ||
            !load_bytes(fd, bytes)) return false;
        history = !bytes.compare(0, 4, "SVJ3");
        trash.deletion = history || !bytes.compare(0, 4, "SVJ2");
        if (bytes.size() != encode().size()) return false;
        size_t pos = 4;
        auto get = [&](auto &v) { memcpy(&v, bytes.data() + pos, sizeof v); pos += sizeof v; };
        get(slot); get(clear); get(payload_crc);
        for (auto *v : {&parent, &base, &prepared}) {
            get(v->filesystem); get(v->inode); get(v->generation); get(v->changes);
        }
        if (trash.deletion) {
            get(trash.slot); get(trash.deletion);
            auto &v = trash.version;
            get(v.filesystem); get(v.inode); get(v.generation); get(v.changes);
            if ((!history && slot < 0) || trash.slot < 0 || trash.slot >= library_slots || !trash.deletion || !v.filesystem) return false;
            if (history && (clear || trash.slot >= history_slots || !base.filesystem)) return false;
        }
        return slot >= -1 && slot < library_slots && clear <= 1 && parent.filesystem &&
               prepared.filesystem && !same(prepared, base) && bytes == encode();
    }

    bool valid(const std::string &bytes) const {
        std::string label, payload;
        Session decoded;
        // Exclude the trailing CRC itself: a valid CRC-appended stream has
        // a constant residue. The decoder checks the omitted field separately.
        if (bytes.size() < 4 || checksum(bytes, bytes.size() - 4) != payload_crc) return false;
        if (slot >= 0 && (!unwrap(bytes, label, payload) || label.empty() != bool(clear))) return false;
        return decoded.decode(slot < 0 ? bytes : payload) && decoded.files.empty() == bool(clear) &&
               (!history || !decoded.damaged_edits);
    }

    // Refresh only the directory change counter and tree epoch. The original
    // parent, journal inode and both publication endpoints stay pinned.
    bool change(const std::string &from, const char *to, const file_version_t &source) const {
        for (int retry = 0; retry < 4; ++retry) {
            auto epoch = szpont_tree_epoch();
            file_version_t dir{}, current{};
            if (szpont_lversion(root.c_str(), &dir) || !same(dir, parent) ||
                szpont_lversion(path.c_str(), &current) || !exact(current, record)) return false;
            if (to && trash.deletion &&
                (szpont_lversion((root + "/" + bin(trash.slot) + ".conf").c_str(), &current) ||
                 !exact(current, trash.version))) return false;
            if (!szpont_publish_sibling(from.c_str(), to, &source, to && base.filesystem ? &base : nullptr,
                                        &dir, epoch)) return true;
            if (errno != EAGAIN) break;
        }
        return false;
    }

    int resolve(File &target, ProfileTask *publisher = nullptr) {
        const auto destination = root + "/" + (slot < 0 ? profile_name() : slot_name(slot)) + ".conf";
        file_version_t dir{}, current{};
        if (szpont_lversion(root.c_str(), &dir) || !same(dir, parent)) return EIO;
        // A live publisher already checked the exact staged bytes. On restart
        // decode once, then rely on the pinned inode and change counter.
        bool verified = publisher != nullptr;
        auto verify = [&](int fd) {
            std::string bytes;
            if (!private_file(fd)) return false;
            if (!verified) verified = load_bytes(fd, bytes, slot >= 0) && valid(bytes);
            return verified;
        };
        auto observe = [&] {
            current = {};
            auto state = target.snapshot([&](int fd, const std::string &) {
                if (fversion(fd, &current) || !current.filesystem) return false;
                return !exact(current, prepared) || verify(fd);
            });
            return state == ProfileRead::Loaded || state == ProfileRead::Missing;
        };
        if (!observe()) return EIO;
        std::optional<File> archived;
        std::string archive_path;
        bool archive_present = false;
        if (trash.deletion && (exact(current, base) || exact(current, prepared))) {
            archive_path = root + "/" + bin(trash.slot) + ".conf";
            archived.emplace(bin(trash.slot));
            if (archived->open_locked(true) != ProfileRead::Loaded) return EIO;
            bool replaced = false;
            auto state = archived->snapshot([&](int fd, const std::string &) {
                file_version_t token{};
                if (fversion(fd, &token)) return false;
                if (!exact(token, trash.version)) { replaced = true; return true; }
                Archive item;
                return item.read(fd, trash.slot, history) && exact(item.row.version, trash.version) &&
                       item.row.deletion == trash.deletion && ((!clear && !history) ||
                       (item.source == slot && exact(item.version, base)));
            });
            archive_present = state == ProfileRead::Loaded && !replaced;
            // An installed restore may already have consumed its copy. Never
            // unlink a replacement. An unreadable entry can be transient.
            if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return EIO;
            if (!archive_present && (clear || history) && exact(current, prepared)) return EIO;
        }
        // Cancel an unpublished SVJ1 removal (no archive) or a lost archive
        // dependency. Leave the original slot intact and retire only the stage.
        const bool needs_archive = trash.deletion || (slot >= 0 && clear);
        if (exact(current, base) && (!needs_archive || archive_present)) {
            File pending(stage);
            if (pending.open_locked(false) != ProfileRead::Loaded) return EIO;
            auto staged = pending.snapshot([&](int fd, const std::string &) {
                file_version_t token{};
                return !fversion(fd, &token) && exact(token, prepared) && verify(fd);
            });
            // A missing stage with the original still installed cannot be
            // replayed. Retire its intent after syncing and rechecking the
            // original below. Do not confuse a transient read error with loss.
            if (staged == ProfileRead::Loaded) {
                if (!publisher && !sync_parent_directory(path)) return EIO;
                change(root + "/" + stage + ".conf", destination.c_str(), prepared);
                if (!observe() || exact(current, base)) return EIO;
            } else if (staged != ProfileRead::Missing || !history) return EIO;
        }
        // A third version wins. Never install the old stage over it. Sync
        // the winner before dropping the only durable evidence of the intent.
        const auto winner = current;
        bool installed = exact(winner, prepared);
        if (publisher && installed) publisher->action = ProfileTask::Action::Sync;
        if (!sync_parent_directory(destination) || !observe() || !exact(current, winner)) return EIO;
        // A restore consumes the archive only after the destination barrier.
        // Keep the intent until this second namespace change is durable too.
        if (installed && !clear && !history && archive_present &&
            (!change(archive_path, nullptr, trash.version) || !sync_parent_directory(archive_path))) return EIO;
        // A superseded stage is reusable even if guarded cleanup fails.
        if (!installed) change(root + "/" + stage + ".conf", nullptr, prepared);
        if (!change(path, nullptr, record) || !sync_parent_directory(path)) return EIO;
        return publisher && !installed ? EEXIST : 0;
    }

    int recover(bool reading) {
        // Ordinary reads also work on a read-only profile. Release the shared
        // lock before upgrading and re-read the intent under exclusive lock.
        if (reading) {
            reader.emplace(name);
            auto state = reader->open_locked(false);
            if (state == ProfileRead::Loaded)
                state = reader->snapshot([](int, const std::string &) { return true; });
            if (state == ProfileRead::Missing) return 0;
            if (state != ProfileRead::Loaded) return EIO;
            reader.reset();
        }
        if (guard.open_locked(true) != ProfileRead::Loaded) return EIO;
        auto state = guard.snapshot([&](int fd, const std::string &) { return decode(fd); });
        if (state == ProfileRead::Missing) return 0;
        if (state != ProfileRead::Loaded) return EIO;
        File target(slot < 0 ? profile_name() : slot_name(slot));
        if (target.open_locked(true) != ProfileRead::Loaded) return EIO;
        int error = resolve(target);
        if (error) return error;
        trash = {};
        history = false;
        // Reset ProfileFile's expected destination for a subsequent save.
        return guard.snapshot([](int, const std::string &) { return false; }) == ProfileRead::Missing ? 0 : EIO;
    }

    int publish(File &target, ProfileTask &task, const ProfileVersion &original) {
        slot = task.operation == Library::Legacy ? -1 : task.session->named.slot;
        clear = task.clear;
        base = original.token;
        auto &candidate = *task.candidate;
        if (candidate.bytes.size() < 4) return EINVAL;
        history = task.operation == Library::Update || (slot < 0 && !clear && task.session->lease);
        payload_crc = checksum(candidate.bytes, candidate.bytes.size() - 4);
        if (!valid(candidate.bytes)) return EINVAL;
        if (szpont_lversion(root.c_str(), &parent) || !parent.filesystem) return EIO;
        auto store = [&](File &file, const std::string &bytes, file_version_t &token) {
            return file.publish([&](FILE *out) {
                return fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
            }, {}, task.message, [&](int fd, const std::string &) {
                std::string check;
                return private_file(fd) && !fversion(fd, &token) && token.filesystem &&
                       load_bytes(fd, check, true) && check == bytes;
            });
        };
        {
            File pending(stage);
            if (pending.open_locked(true) != ProfileRead::Loaded) return EIO;
            auto state = pending.snapshot([](int fd, const std::string &) { return private_file(fd); });
            if (state != ProfileRead::Missing && state != ProfileRead::Loaded) return EIO;
            if (store(pending, candidate.bytes, prepared) != ProfileSave::Saved) return EIO;
        }
        candidate.token = prepared;
        if (history || (slot >= 0 && clear)) {
            if (int error = archive(task, original)) {
                if (history) task.message = tr("Cannot archive previous version; collection unchanged");
                return error;
            }
        }
        // Bind the pending decision to the prepared inode before an intent
        // can make it visible, including a crash inside store(guard, ...).
        if (task.original) {
            task.recovery_error = task.persist(true);
            if (task.recovery_error) return EIO;
        }
        task.action = ProfileTask::Action::Verify;
        auto result = store(guard, encode(), record);
        if (result == ProfileSave::Conflict) return EEXIST;
        if (result != ProfileSave::Saved) return EAGAIN;
        int error = resolve(target, &task);
        return error == EIO ? EAGAIN : error;
    }
};

int ImageViewerWindow::ProfileTask::scan() {
    auto &target = session->named;
    const bool preview = operation == Library::Browse;
    if (review && review->legacy) {
        ProfileIO::ProfileFile file(profile_name());
        ProfileVersion observed;
        auto state = file.open_locked(false);
        if (state == ProfileRead::Loaded)
            state = file.snapshot([&](int fd, const std::string &) {
                return !fversion(fd, &observed.token) && observed.token.filesystem && load_bytes(fd, observed.bytes);
            });
        if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return EIO;
        if (!preview) {
            if (!(observed == *review->legacy)) return EEXIST;
        } else {
            *review->legacy = std::move(observed);
            auto disk = std::make_shared<Session>();
            if (state == ProfileRead::Loaded) {
                if (!disk->decode(review->legacy->bytes)) review->damaged = true;
                else if (!disk->files.empty()) review->disk = std::move(disk);
            }
        }
    }
    for (int slot = 0; slot < library_slots; ++slot) {
        ProfileIO::ProfileFile file(slot_name(slot));
        auto state = file.open_locked(false);
        ProfileVersion observed;
        if (state == ProfileRead::Loaded) {
            state = file.snapshot([&](int fd, const std::string &) {
                return !fversion(fd, &observed.token) && observed.token.filesystem && load_bytes(fd, observed.bytes, true);
            });
        }
        if (state != ProfileRead::Loaded && state != ProfileRead::Missing) {
            if (!preview || review) return EIO;
            ++unreadable;
            continue;
        }
        if (review) {
            if (preview) review->versions.push_back(observed.token);
            else if (!exact(review->versions.at(slot), observed.token)) return EEXIST;
        }
        NamedList row{slot, {}, observed.token};
        if (state == ProfileRead::Loaded) {
            Session decoded;
            std::string payload;
            bool wrapped = unwrap(observed.bytes, row.name, payload);
            if (wrapped && operation == Library::Restore && row.name == target.name) {
                message = tr("A collection with this name already exists; use Restore as");
                return EEXIST;
            }
            if (!wrapped || !decoded.decode(payload) ||
                row.name.empty() != decoded.files.empty()) {
                // Never recycle damaged slots without explicit deletion.
                if (review && preview && slot == review->slot) review->damaged = true;
                if (operation == Library::Browse) catalog.push_back({slot, {}, observed.token});
                continue;
            }
            if (!row.name.empty()) {
                if (operation == Library::Browse) {
                    row.count = decoded.files.size();
                    row.position = decoded.active;
                    // Follow an update by slot, never by a recycled name. A
                    // colliding Create has only a name and no original slot.
                    if (review && !review->legacy && (slot == review->slot ||
                        (review->slot < 0 && row.name == review->name))) {
                        decoded.named = row;
                        review->disk = std::make_shared<Session>(std::move(decoded));
                    }
                    catalog.push_back(std::move(row));
                } else if (row.name == target.name && slot != target.slot) {
                    message = tr("A collection with this name already exists");
                    return EEXIST;
                }
                continue;
            }
        }
        if ((operation == Library::Create || operation == Library::Restore) && target.slot < 0) {
            target.slot = slot;
            target.version = observed.token;
        }
    }
    if ((operation == Library::Create || operation == Library::Restore) && target.slot < 0) {
        message = tr("No free collection slot");
        return ENOSPC;
    }
    return 0;
}

// Only the executor touches the profile. Keep the staged inode as well as the
// serialized nonce: even a byte-for-byte replacement is a different version.
int ImageViewerWindow::ProfileTask::run() {
    int result = execute();
    if (action == Action::Read || clear || archived.deletion || operation == Library::Rename || session->historical)
        return result;
    if (result == EEXIST && !original && !recovery) recovery_error = persist(false);
    if (!result && recovery) {
        action = Action::Sync;
        if (recovery->remove()) {
            message = tr("Published; retry recovery cleanup");
            return EIO;
        }
    }
    return result;
}

int ImageViewerWindow::ProfileTask::execute() {
    const bool writing = action == Action::Save || action == Action::Clear;
    const bool named = operation != Library::Legacy;
    auto &target = session->named;
    if (writing && validate_tree && !validate_tree(*session)) {
        message = tr("Paths changed; review tree again");
        return EBUSY;
    }
    // Pin folder entries on the first save, before a name or version check
    // can divert the request to review. Never re-enumerate the live canvas.
    if (writing && folder_selection) {
        for (auto &entry : session->files) {
            if (entry.version.inode) continue;
            if (!entry.pinned.lookup(entry.path) || !S_ISREG(entry.pinned.info.st_mode)) {
                message = tr("Cannot identify image: ") + entry.path;
                return ENOENT;
            }
            entry.version = entry.pinned.token();
        }
        folder_selection = false;
    }
    // Serialize allocation and uniqueness checks through publication. No
    // shared index needs rewriting when a single collection changes.
    CollectionJournal journal;
    if (int error = journal.recover(action == Action::Read)) return error;
    if (operation == Library::Trash) return journal.browse(*this);
    // A selection is a normal Create/Update. Never set journal.trash here:
    // SVJ2 would consume the source on commit (including restart replay).
    if (archived.deletion && (operation == Library::Browse ||
        (writing && (operation == Library::Create || operation == Library::Update)))) {
        CollectionJournal::Archive item;
        CollectionJournal::File archive(journal.bin(archived.slot));
        if (int error = journal.read_archive(archive, archived, item, false)) return error;
        if (operation == Library::Browse) {
            std::string label, payload;
            if (!unwrap(item.bytes, label, payload) || label != archived.name || !session->decode(payload) ||
                session->files.empty() || session->damaged_edits) return EINVAL;
        }
    }
    if (writing && (operation == Library::Restore || operation == Library::Purge)) {
        int error = journal.from_trash(*this);
        if (error || operation == Library::Purge) return error;
        target.slot = -1;
    }
    if (operation == Library::Browse || (writing && (review || operation == Library::Create ||
        operation == Library::Restore || operation == Library::Rename))) {
        int error = scan();
        if (error || operation == Library::Browse) return error;
    }
    ProfileIO::ProfileFile file(named ? slot_name(target.slot) : profile_name());
    auto state = file.open_locked(writing);
    ProfileVersion observed;
    bool synced = false;
    if (state == ProfileRead::Loaded) {
        state = file.snapshot([&](int fd, const std::string &path) {
            if (fversion(fd, &observed.token) || !observed.token.filesystem || !load_bytes(fd, observed.bytes, named))
                return false;
            // snapshot checks the name and descriptor version again after the
            // barrier, while the shared profile lock is still held.
            if ((action == Action::Sync || action == Action::Verify) && observed == *candidate)
                synced = sync_parent_directory(path);
            return true;
        });
    }
    if (state == ProfileRead::Conflict) return EEXIST;
    if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return EIO;
    auto unchanged = [&] { return named ? exact(observed.token, target.version) : observed == *base; };
    if (action == Action::Read) {
        if (named) {
            if (!unchanged()) return EEXIST;
            std::string name, payload;
            return unwrap(observed.bytes, name, payload) && name == target.name && session->decode(payload) &&
                   !session->files.empty() ? 0 : EINVAL;
        }
        if (base && !(observed == *base)) return EEXIST;
        *candidate = std::move(observed);
        return resume && state == ProfileRead::Loaded && !session->decode(candidate->bytes) ? EINVAL : 0;
    }
    if (action == Action::Sync || action == Action::Verify) {
        // A matching inode and nonce let us finish the barrier under the same
        // lock as verification. Never demote a known publication to a write.
        if (observed == *candidate) {
            action = Action::Sync;
            return synced ? 0 : EIO;
        }
        if (action == Action::Sync || !unchanged()) return EEXIST;
        // Definitely not installed. Only an explicit retry may publish again.
        action = clear ? Action::Clear : Action::Save;
        message = tr("Saved list unchanged; original snapshot retained");
        return EIO;
    }
    if (!unchanged()) return EEXIST;
    if (candidate->bytes.empty()) {
        std::string bytes;
        // The original random SVW nonce identifies the named lineage across
        // updates and renames. Revision checks still require the exact inode.
        if (operation == Library::Update || (!named && !clear && state == ProfileRead::Loaded)) {
            Session previous;
            std::string label, payload;
            if ((named && (!unwrap(observed.bytes, label, payload) || label != target.name || label.empty())) ||
                !previous.decode(named ? payload : observed.bytes) || (named && previous.files.empty())) {
                message = tr("Cannot verify previous collection; save as a new collection");
                return EINVAL;
            }
            // Preserve recoverable originals verbatim, including damaged edit
            // tails. Only the replacement must have a fully valid edit stream.
            session->lease = previous.files.empty() ? 0 : previous.lease;
            if (!previous.files.empty() && !session->lease &&
                (getentropy(&session->lease, sizeof session->lease) || !session->lease)) return EIO;
        } else if (operation == Library::Create || !named) session->lease = 0;
        if (operation == Library::Rename) {
            std::string old;
            if (!unwrap(observed.bytes, old, bytes) || old.empty()) return EINVAL;
        } else {
            if (!session->encode(bytes, selection.get())) return EINVAL;
        }
        if (named) wrap(bytes, clear ? std::string{} : target.name);
        candidate->bytes.swap(bytes);
    }
    if (repair) {
        // Repeat on a write retry, never after a possible publication. Skipped
        // slots keep their original records and are not part of the approval.
        for (size_t i = 0; i < session->files.size(); ++i) {
            if (session->skipped.count(i)) continue;
            const auto &entry = session->files[i];
            Snapshot named;
            if (!named.lookup(entry.path) || !entry.accepts(named)) {
                message = tr("Image or folder changed: ") + entry.path;
                return ENOENT;
            }
        }
    }
    // A no-op still needs the locked version and source checks above. Keep
    // the actual disk token for subsequent saves and conflict recovery.
    if ((operation == Library::Update || (!named && !clear)) && candidate->bytes == observed.bytes) {
        candidate->token = observed.token;
        return 0;
    }
    return journal.publish(file, *this, observed);
}

void ImageViewerWindow::submit_profile(const std::shared_ptr<ProfileTask> &task) {
    const bool busy = task->resume || task->action != ProfileTask::Action::Read;
    task->generation = profile_generation_ + 1;
    dispatch([task] { return task->run(); }, [this, task](int error) { finish_profile(task, error); });
    ++profile_generation_;
    profile_busy_ = busy;
    update();
}

void ImageViewerWindow::finish_profile(const std::shared_ptr<ProfileTask> &task, int error) {
    using Action = ProfileTask::Action;
    // A baseline probe never opens a document or supersedes a newer read.
    if (task->action == Action::Read && !task->resume) {
        if (!error && !profile_base_ && task->generation == profile_generation_) profile_base_ = task->candidate;
        return;
    }
    if (task->generation != profile_generation_) return;
    profile_busy_ = false;
    update();
    const bool current = session_current(task->ticket) && task->revision == worker_revision();
    const bool named = task->operation != Library::Legacy;
    if (task->action == Action::Read) {
        // A manual open during the first read still needs a compare-and-swap
        // baseline, but a stale Resume must not advance an existing baseline.
        const bool apply = !closing_ && current && !refresh_blocked();
        if (!named && (apply || !profile_base_) && (!error || error == EINVAL)) profile_base_ = task->candidate;
        if (!apply) return;
        if (error) {
            if (named) {
                fail(tr("Collections"), error == EEXIST ? tr("Collection changed; reopen Collections") :
                     tr("Cannot read collection; reopen Collections"));
                return;
            }
            fail(tr("collection"), error == EINVAL ? tr("Invalid saved list; use Clear list") :
                 error == EEXIST ? tr("Saved list changed while reading; retry Resume") : tr("Cannot read saved list; retry Resume"));
            return;
        }
        if (task->operation == Library::Browse || task->operation == Library::Trash) {
            show_collections(std::move(task->catalog), task->unreadable, task->operation == Library::Trash);
            return;
        }
        auto &session = task->session;
        if (session->files.empty()) {
            if (!task->startup) fail(tr("collection"), tr("No saved list"));
            return;
        }
        start_open(session->files[session->active].path, {}, 0, OpenMode::Inspect, 0, 0, {}, nullptr, false, session);
        return;
    }
    if (error == EAGAIN) {
        try { submit_profile(task); return; }
        catch (const std::bad_alloc &) { error = ENOMEM; }
    }
    if (task->archived.deletion && (task->operation == Library::Create || task->operation == Library::Update)) {
        const auto &name = task->session->named.name;
        if (error) {
            if (task->action == Action::Sync) fail(name, tr("Published; reopen Collections to finish sync"));
            else if (task->action == Action::Verify) fail(name, tr("Publication uncertain; reopen Collections to verify"));
            else {
                const std::string reason = !task->message.empty() ? task->message :
                    error == EEXIST ? tr("Source or destination changed; reopen Trash") : viewer_error(error);
                fail(name, tr("Not published · ") + reason);
            }
        } else {
            // The open canvas still represents its old revision. Do not advance
            // its CAS baseline or a later save could overwrite the merged edits.
            status_.clear();
            notice_ = tr("Saved: ") + name + tr(" · Trash kept · Open from Collections");
            update();
        }
        return;
    }
    if (task->session->historical) {
        if (error) {
            fail(tr("Versions"), task->action == Action::Sync || task->action == Action::Verify ?
                tr("Restore not confirmed; reopen Collections to verify") : !task->message.empty() ? task->message :
                error == EEXIST ? tr("Collection changed; review Versions again") : viewer_error(error));
        } else {
            auto &row = task->session->named;
            row.version = task->candidate->token;
            if (!named) profile_base_ = task->candidate;
            notice_ = tr("Restored: ") + row.name;
            if (current && !refresh_blocked() && task->session->edit_generation == edit_generation_)
                open_reviewed(task->session);
        }
        return;
    }
    if (task->operation == Library::Restore || task->operation == Library::Purge) {
        if (closing_) return;
        if (error) {
            fail(tr("Collection trash"), task->action == Action::Sync ? tr("Restored; reopen Collections to finish sync") :
                 task->action == Action::Verify ? tr("Restore uncertain; reopen Collections to verify") :
                 !task->message.empty() ? task->message : error == EEXIST ? tr("Entry changed; reopen Trash") : viewer_error(error));
        } else if (task->operation == Library::Purge) {
            notice_ = tr("Trash entry permanently deleted · Images kept");
            if (current && !refresh_blocked()) browse_collections(true);
        } else {
            auto row = task->session->named;
            row.version = task->candidate->token;
            notice_ = tr("Restored: ") + row.name;
            if (current && !refresh_blocked()) save_collection(false, Library::Open, row);
        }
        return;
    }
    if (error) {
        if (task->repair && !task->review && error == ENOENT && task->action == Action::Save) {
            fail(tr("collection"), task->message + tr(" · Resume to review again"));
            return;
        }
        pending_profile_ = task;
        if (error == EEXIST || task->recovery_error) {
            task->conflict = true;
            profile_error_ = task->recovery_error ? tr("Recovery write failed · free space and retry Resume") :
                             tr("Collection changed · Resume to review");
            if (!closing_ && !refresh_blocked()) resolve_profile(false);
        } else if (task->action == Action::Sync) profile_error_ = tr("List published; Resume to retry folder sync");
        else if (task->action == Action::Verify) profile_error_ = tr("Publication uncertain; Resume to verify");
        else profile_error_ = (task->message.empty() ? std::string(viewer_error(error)) : task->message) + tr(" · Resume to retry");
        return;
    }
    if (!named) profile_base_ = task->candidate;
    else {
        auto &row = task->session->named;
        const bool same_list = row.slot == opened_list_.slot && exact(row.version, opened_list_.version);
        row.version = task->candidate->token;
        if (same_list || (task->saves_canvas && current &&
                          task->session->edit_generation == edit_generation_))
            opened_list_ = task->clear ? NamedList{} : row;
    }
    if (task->saves_canvas && current && current_ && task->session->edit_generation == edit_generation_)
        collection_saved();
    if (task->open_disk) {
        // Only after journal recovery and the final directory barrier. A
        // subsequent change must not silently switch which list we open.
        notice_ = tr("Local copy saved: ") + task->session->named.name;
        if (!current || closing_ || refresh_blocked()) return;
        auto read = std::make_shared<ProfileTask>();
        read->resume = true;
        read->ticket = worker_ticket();
        read->revision = worker_revision();
        if (task->review->legacy) read->base = task->review->legacy;
        else {
            read->operation = Library::Open;
            read->session->named = task->review->disk->named;
        }
        submit_profile(read);
        return;
    }
    if (task->repair) {
        if (!task->validate_tree && current && !refresh_blocked() && task->session->edit_generation == edit_generation_)
            open_reviewed(task->session);
        else if (!closing_) notice_ = named ? tr("Repaired list saved · use Collections to open") : tr("Repaired list saved · Resume to open");
        return;
    }
    if (current && !closing_) {
        status_.clear();
        if (named) {
            notice_ = task->session->named.name + (task->clear ? tr(" · Moved to Trash; images kept") :
                task->operation == Library::Rename ? tr(" · Collection renamed") : tr(" · List, view and edits saved"));
        } else notice_ = task->clear ? tr("Saved collection cleared") : tr("Collection, view and edits saved");
    }
}

void ImageViewerWindow::resolve_profile(bool closing) {
    using Action = ProfileTask::Action;
    if (pending_profile_->conflict) {
        if (!pending_profile_->clear && pending_profile_->operation != Library::Rename)
            return review_profile(closing);
        // Rename and removal carry no local list. Never apply them to a
        // different revision or open another document as a side effect.
        confirm_->present(tr("Collection changed"), tr("Cancel this rename or removal and keep the disk version?"),
            tr("Keep disk"), [this, closing] {
                pending_profile_.reset();
                profile_error_.clear();
                if (closing) close();
                else update();
            });
        return;
    }
    const auto action = pending_profile_->action;
    const bool sync = action == Action::Sync, verify = action == Action::Verify;
    const char *title = sync ? tr("List published; folder sync pending") :
                        verify ? tr("List publication uncertain") : tr("List not published");
    const char *retry = sync ? tr("Sync folder") : verify ? tr("Verify") :
                        pending_profile_->clear ? tr("Retry clear") : tr("Retry save");
    std::string detail = profile_error_;
    if (!sync && !verify && !pending_profile_->clear &&
        (!session_current(pending_profile_->ticket) || pending_profile_->revision != worker_revision()))
        detail += tr("\nRetry saves the earlier list, view and edits.");
    confirm_->present(title, detail, retry,
        [this, closing] {
            try { submit_profile(pending_profile_); }
            catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to retry")); return; }
            pending_profile_.reset();
            profile_error_.clear();
            closing_ = closing;
        }, closing && !pending_profile_->recovery ? tr("Close anyway") : tr("Discard request"), [this, closing] {
            discard_profile(closing);
        });
}

void ImageViewerWindow::discard_profile(bool closing) {
    auto request = pending_profile_;
    if (!request || profile_busy_) return;
    auto finish = [this, request, closing](int error) {
        profile_busy_ = false;
        if (request != pending_profile_) return;
        if (error) {
            profile_error_ = tr("Cannot remove recovery record · Resume to retry");
            update();
            return;
        }
        pending_profile_.reset();
        profile_error_.clear();
        if (closing) close();
        else update();
    };
    if (!request->recovery) return finish(0);
    dispatch([request] { return request->recovery->remove(); }, finish);
    profile_busy_ = true;
    update();
}

struct ImageViewerWindow::ConflictWindow : Window {
    ImageViewerWindow &viewer;
    std::shared_ptr<ProfileTask> pending, probe;
    std::shared_ptr<const ProfileTask> local;
    std::shared_ptr<TextBox> name = std::make_shared<TextBox>();
    std::shared_ptr<Label> hint = std::make_shared<Label>("");

    ConflictWindow(ImageViewerWindow &owner, std::shared_ptr<ProfileTask> read)
        : Window({ui_px(700), ui_px(456)}, tr("Review collection conflict")), viewer(owner),
          pending(owner.pending_profile_), probe(std::move(read)),
          local(pending->original ? pending->original : pending) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> w, int x, int y, int width, int height = 32) {
            add_child(w);
            w->set_bounds({ui_px(x), ui_px(y), ui_px(width), ui_px(height)});
        };
        auto button = [&](const char *text, int x, int y, int width, auto run) {
            auto b = std::make_shared<Button>(text);
            b->on_click.connect(run);
            place(b, x, y, width);
        };
        auto &review = *probe->review;
        const auto &disk = review.disk;
        auto title = review.legacy ? std::string(tr("Resume list")) : review.name;
        bool stale = local->restored && (review.legacy ? !exact(local->base->token, review.legacy->token) :
                     review.slot >= 0 && !exact(local->session->named.version, review.versions.at(review.slot)));
        const char *heading = pending->review ? tr("Library changed again · ") : stale ? tr("Original version changed · ") :
                              local->restored ? tr("Recovered save · ") : tr("Save conflict · ");
        place(std::make_shared<Label>(heading + title), 12, 4, 676);
        auto column = [&](int x, std::string title, const Session &session, const Files &files) {
            place(std::make_shared<Label>(title), x, 40, 332);
            auto zoom = session.view.fit ? tr("Fit") : std::to_string(int(session.view.zoom * 100)) + "%";
            place(std::make_shared<Label>(std::to_string(files.size()) + tr(" images · Start ") +
                  std::to_string(session.active + 1) + " · " + zoom + (session.damaged_edits ? tr(" · Edit damage") : "")), x, 72, 332);
            auto list = std::make_shared<ListBox>();
            std::vector<ListEntry> entries;
            for (const auto &entry : files) {
                auto label = std::to_string(entries.size() + 1) + (entry.edit ? tr(" · Edited · ") : " · ");
                entries.push_back({label + viewer.filename_only(entry.path), entry.path, {}});
            }
            list->set_entries(std::move(entries));
            list->set_selected(int(session.active));
            place(list, x, 104, 332, 152);
        };
        column(12, tr("Local · at save time"), *local->session, local->selection ? *local->selection : local->session->files);
        if (disk) {
            const bool changed = !review.legacy && disk->named.name != title;
            column(356, changed ? tr("Renamed or reused · ") + disk->named.name : tr("Disk · ") + title, *disk, disk->files);
        } else place(std::make_shared<Label>(review.damaged ? tr("Disk · damaged slot") : tr("Disk · removed or cleared")), 356, 40, 332);
        place(std::make_shared<Label>(tr("Copy name")), 12, 268, 108);
        const std::string copy_base = review.legacy ? "Resume list" : review.name;
        name->set_text(copy_base.size() + 5 <= name_limit ? copy_base + " copy" : "");
        place(name, 124, 268, 564);
        place(hint, 12, 304, 676);
        hint->set_text(pending->recovery_error ? tr("Recovery failed: check free space and permissions. Local copy kept in memory.") :
                       local->restored ? tr("Recovered local save. Review the current disk version before replacing.") :
                       tr("Save & open disk saves your copy first. Later keeps this save pending."));
        button(review.closing ? tr("Save copy & close") : tr("Save copy"), 12, 346, 186, [this] { choose(false, false); });
        if (disk) {
            button(tr("Save & open disk"), 206, 346, 186, [this] { choose(false, true); });
            button(tr("Replace disk…"), 400, 346, 172, [this] { choose(true, false); });
        }
        button(tr("Later"), 580, 346, 108, [this] { close(); });
        button(tr("Discard request…"), 12, 402, 186, [this] {
            close();
            viewer.confirm_->present(tr("Discard pending collection save?"), tr("The local snapshot will be released. Images stay on disk."),
                tr("Discard"), [owner = &viewer, request = pending, closing = probe->review->closing] {
                    if (owner->pending_profile_ != request) return;
                    owner->discard_profile(closing);
                });
        });
        if (local->restored && !review.closing) button(tr("Open local"), 206, 402, 186, [this] {
            if (viewer.pending_profile_ != pending || viewer.profile_busy_ || viewer.refresh_blocked()) return;
            auto session = std::make_shared<Session>(*local->session);
            session->named.slot = temporary_selection;
            session->lease = 0;
            close();
            viewer.start_open(session->files[session->active].path, {}, 0, OpenMode::Inspect, 0, 0, {}, nullptr, false, session);
        });
        set_focused_widget(name.get());
    }

    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) close();
    }

    void choose(bool replace, bool open) try {
        auto review = probe->review;
        auto copy = ProfileIO::trim(name->text());
        if (!replace) {
            if (!valid_name(copy)) { hint->set_text(tr("Enter a name of 1–80 bytes without control characters.")); return; }
            for (const auto &row : probe->catalog)
                if (row.name == copy) { hint->set_text(tr("Choose an unused name.")); return; }
            if (probe->catalog.size() >= library_slots) { hint->set_text(tr("Library full. Free a slot in another window, then review again.")); return; }
        }
        // Rebuild only the destination and publication state. The original
        // request survives repeated conflicts, including a racing Save copy.
        auto task = std::make_shared<ProfileTask>();
        task->original = local;
        task->recovery = pending->recovery;
        task->review = review;
        task->open_disk = open;
        task->action = ProfileTask::Action::Save;
        task->ticket = local->ticket;
        task->revision = local->revision;
        task->selection = local->selection;
        task->session = std::make_shared<Session>(*local->session);
        task->folder_selection = local->folder_selection;
        task->saves_canvas = local->saves_canvas;
        task->repair = local->repair;
        task->validate_tree = local->validate_tree;
        task->operation = replace ? (review->legacy ? Library::Legacy : Library::Update) : Library::Create;
        task->session->named = replace ? review->disk->named : NamedList{-1, copy};
        task->base = review->legacy;
        auto apply = [owner = &viewer, request = pending, task] {
            if (owner->pending_profile_ != request || owner->profile_busy_ || !owner->worker_available()) return;
            try { owner->submit_profile(task); }
            catch (const std::bad_alloc &) { owner->fail(tr("collection"), tr("Not enough memory to save")); return; }
            owner->pending_profile_.reset();
            owner->profile_error_.clear();
            owner->closing_ = task->review->closing && !task->open_disk;
        };
        close();
        if (replace) viewer.confirm_->present(tr("Replace reviewed disk version?"),
            (review->legacy ? std::string(tr("Resume list")) : review->disk->named.name) +
            tr("\nIts list, view and edits will be replaced by your snapshot."), tr("Replace"), apply);
        else apply();
    } catch (const std::bad_alloc &) { hint->set_text(tr("Not enough memory to save. Try again.")); }
};

void ImageViewerWindow::review_profile(bool closing) try {
    if (profile_busy_ || !worker_available()) return;
    stop_slides();
    auto pending = pending_profile_;
    auto local = pending->original ? pending->original : pending;
    auto probe = std::make_shared<ProfileTask>();
    probe->operation = Library::Browse;
    probe->review = std::make_shared<ProfileReview>();
    auto &review = *probe->review;
    review.closing = closing;
    if (local->operation == Library::Legacy) review.legacy = std::make_shared<ProfileVersion>();
    else {
        review.slot = local->operation == Library::Create ? -1 : local->session->named.slot;
        review.name = local->session->named.name;
    }
    dispatch([probe, pending] {
        // A failed publication checkpoint still has its earlier decision
        // record. Keep the error visible until the user retries the save.
        if (pending->recovery_error) {
            if (!pending->recovery || pending->recovery->newest == Recovery::none)
                pending->recovery_error = pending->persist(false);
            else if (!pending->original) pending->recovery_error = pending->recovery->settle();
        }
        return probe->run();
    }, [this, pending, probe](int error) {
        profile_busy_ = false;
        probe->review->closing |= closing_;
        closing_ = false;
        update();
        if (pending_profile_ != pending || refresh_blocked()) return;
        profile_error_ = pending->recovery_error ? tr("Recovery failed · check space and permissions; retry Resume") :
                         tr("Collection pending · Resume to review");
        if (error) {
            confirm_->present(tr("Cannot review collection"), pending->recovery_error ?
                tr("Recovery failed. Check free space and permissions. Local snapshot kept in memory.") :
                tr("The local snapshot is still pending."), tr("Retry"),
                [this, pending, closing = probe->review->closing] {
                    if (pending_profile_ == pending) review_profile(closing);
                }, tr("Discard request"), [this, pending, closing = probe->review->closing] {
                    if (pending_profile_ != pending) return;
                    discard_profile(closing);
                });
            return;
        }
        library_window_ = std::make_shared<ConflictWindow>(*this, probe);
        library_window_->show();
    });
    ++profile_generation_;
    profile_busy_ = true;
    update();
} catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to review")); }

void ImageViewerWindow::read_profile(bool resume, bool startup) try {
    if (!worker_available() || closing_ || profile_busy_ || pending_profile_) return;
    auto task = std::make_shared<ProfileTask>();
    task->resume = resume;
    task->startup = startup;
    task->ticket = worker_ticket();
    task->revision = worker_revision();
    submit_profile(task);
} catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to read profile")); }

#include "CollectionVersions.hpp"
#include "CollectionTrashSelection.hpp"

struct ImageViewerWindow::LibraryWindow : Window {
    // Row identity is the saved index, not the path (duplicates are legal).
    // Only the permutation is edited. Probing a copy keeps the approved file
    // and parent versions intact, even for a save after a replacement.
    struct Draft {
        ProfileTask read;
        std::vector<size_t> order;
        std::vector<const char *> states;
        size_t start{};

        int load() {
            if (int error = read.run()) return error;
            const auto &source = *read.session;
            start = source.active;
            Session check;
            for (size_t i = 0; i < source.files.size(); ++i) {
                order.push_back(i);
                check.files.assign(1, source.files[i]);
                check.changes.clear();
                if (!check.probe(0, source.files[i].path)) states.push_back(tr("Missing or unavailable"));
                else if (check.changes.empty()) states.push_back(tr("Ready"));
                else states.push_back(check.changes.front().replaced ? tr("Replaced") : tr("Changed"));
            }
            return 0;
        }

        std::shared_ptr<Session> snapshot(const std::set<int> *selected) const {
            auto result = std::make_shared<Session>();
            const auto &source = *read.session;
            result->named = source.named;
            for (size_t i = 0; i < order.size(); ++i) {
                if (selected && !selected->count(int(i))) continue;
                if (order[i] == start) {
                    result->active = result->files.size();
                    if (start == source.active) result->view = source.view;
                }
                result->files.push_back(source.files[order[i]]);
            }
            result->named.count = result->files.size();
            result->named.position = result->active;
            // Never publish subset repairs to either the slot or the resume list.
            if (selected) result->named.slot = temporary_selection;
            return result;
        }
    };

    struct Organizer : Window {
        ImageViewerWindow &viewer;
        std::shared_ptr<Draft> draft;
        std::shared_ptr<ListBox> list = std::make_shared<ListBox>();
        std::shared_ptr<Label> hint = std::make_shared<Label>("");

        Organizer(ImageViewerWindow &owner, std::shared_ptr<Draft> data)
            : Window({ui_px(620), ui_px(460)}, tr("Organize · ") + data->read.session->named.name),
              viewer(owner), draft(std::move(data)) {
            set_app_id("szpontview");
            auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int width, int height = 32) {
                add_child(widget);
                widget->set_bounds({ui_px(x), ui_px(y), ui_px(width), ui_px(height)});
            };
            auto button = [&](const char *title, int x, int y, int width, auto action) {
                auto control = std::make_shared<Button>(title);
                control->on_click.connect(action);
                place(control, x, y, width);
            };
            place(std::make_shared<Label>(tr("Ctrl/Shift: select images · Open selected does not save changes.")), 12, 4, 596);
            place(list, 12, 40, 596, 284);
            place(hint, 12, 326, 596);
            list->set_multiple(true);
            list->on_selected.connect([this](int) { summary(); });
            list->on_activated.connect([this](int) { finish(false); });
            button(tr("Move up"), 12, 364, 128, [this] { move_row(-1); });
            button(tr("Move down"), 148, 364, 132, [this] { move_row(1); });
            button(tr("Set start"), 288, 364, 128, [this] { move_row(0); });
            button(tr("Remove from list"), 424, 364, 184, [this] { remove_rows(); });
            button(tr("Open selected"), 12, 408, 180, [this] { finish(false); });
            button(tr("Save entire list"), 200, 408, 180, [this] { finish(true); });
            button(tr("Cancel"), 488, 408, 120, [this] { close(); });
            refresh(draft->start);
            set_focused_widget(list.get());
        }

        void on_key_down(KeyEvent &event) override {
            if (event.keysym() == XK_Escape) close();
        }

        void summary() {
            hint->set_text(std::to_string(list->selected_indices().size()) + tr(" selected · ") +
                std::to_string(draft->order.size()) + tr(" in draft · Removing entries keeps files on disk."));
        }

        void refresh(size_t focus) {
            std::vector<ListEntry> entries;
            for (auto id : draft->order) {
                const auto &path = draft->read.session->files[id].path;
                auto title = std::to_string(entries.size() + 1) + (id == draft->start ? tr(" · Start · ") : " · ");
                entries.push_back({title + draft->states[id] + " · " + viewer.filename_only(path), path, {}});
            }
            list->set_entries(std::move(entries));
            list->set_selected(int(focus));
            summary();
        }

        void move_row(int delta) {
            const auto &marks = list->selected_indices();
            if (marks.size() != 1) { hint->set_text(tr("Select one image to move or set as start.")); return; }
            int i = *marks.begin(), target = i + delta;
            if (target < 0 || size_t(target) >= draft->order.size()) return;
            if (!delta) draft->start = draft->order[i];
            else std::swap(draft->order[i], draft->order[target]);
            refresh(target);
        }

        void remove_rows() {
            const auto &marks = list->selected_indices();
            auto &order = draft->order;
            if (marks.empty() || marks.size() == order.size()) {
                hint->set_text(tr("Select entries to remove and keep at least one image."));
                return;
            }
            size_t focus = *marks.begin();
            for (auto it = marks.rbegin(); it != marks.rend(); ++it) order.erase(order.begin() + *it);
            if (std::find(order.begin(), order.end(), draft->start) == order.end()) draft->start = order.front();
            refresh(std::min(focus, order.size() - 1));
        }

        void finish(bool save) try {
            const auto &marks = list->selected_indices();
            if (!save && marks.empty()) { hint->set_text(tr("Select images to open.")); return; }
            auto session = draft->snapshot(save ? nullptr : &marks);
            close();
            viewer.stop_slides();
            if (viewer.refresh_blocked() || viewer.profile_busy_ || !viewer.worker_available()) return;
            if (viewer.pending_profile_) { viewer.resolve_profile(false); return; }
            if (!save) {
                viewer.start_open(session->files[session->active].path, {}, 0, OpenMode::Inspect,
                                  0, 0, {}, nullptr, false, session);
                return;
            }
            auto task = std::make_shared<ProfileTask>();
            task->operation = Library::Update;
            task->action = ProfileTask::Action::Save;
            task->session = std::move(session);
            task->ticket = viewer.worker_ticket();
            task->revision = viewer.worker_revision();
            viewer.submit_profile(task);
        } catch (const std::bad_alloc &) { viewer.fail(tr("Collections"), tr("Not enough memory for collection")); }
    };

    ImageViewerWindow &viewer;
    std::vector<NamedList> rows;
    std::shared_ptr<ListBox> list = std::make_shared<ListBox>();
    std::shared_ptr<TextBox> name = std::make_shared<TextBox>();
    std::shared_ptr<Label> hint = std::make_shared<Label>("");

    LibraryWindow(ImageViewerWindow &owner, std::vector<NamedList> catalog, unsigned unreadable, bool trash)
        : Window({ui_px(viewer_span(540)), ui_px(trash ? 398 : 488)}, trash ? tr("Collection trash") : tr("Image collections")),
          viewer(owner), rows(std::move(catalog)) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int width, int height = 32) {
            add_child(widget);
            widget->set_bounds({ui_px(viewer_span(x)), ui_px(y), ui_px(viewer_span(width)), ui_px(height)});
        };
        std::vector<ListEntry> entries;
        for (const auto &row : rows) {
            std::string detail = row.count ? tr("Image ") + std::to_string(row.position + 1) + tr(" of ") +
                std::to_string(row.count) : tr("Invalid data · delete only");
            if (trash) {
                time_t when = row.deleted_at;
                struct tm local{};
                char stamp[32]{};
                if (localtime_r(&when, &local)) strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &local);
                detail = std::string(stamp) + " · #" + std::to_string(row.slot + 1) + " · " + detail;
                if (row.source_present) detail += tr(" · Original still saved");
            }
            entries.push_back({label(row), detail, {}});
        }
        list->set_entries(std::move(entries));
        list->on_selected.connect([this](int i) {
            if (i >= 0 && size_t(i) < rows.size()) name->set_text(rows[i].name);
        });
        list->on_activated.connect([this, trash](int) {
            if (trash) choose_trash(false, false);
            else choose(Library::Open);
        });
        place(list, 12, 12, 516, 220);
        place(std::make_shared<Label>(tr("Name")), 12, 240, 72);
        place(name, 84, 240, 444);
        place(hint, 12, 275, 516);
        auto switch_list = std::make_shared<Button>(trash ? tr("Collections") : tr("Trash…"));
        switch_list->on_click.connect([this, trash] { close(); viewer.browse_collections(!trash); });
        auto cancel = std::make_shared<Button>(tr("Close"));
        cancel->on_click.connect([this] { close(); });
        place(cancel, 420, 354, 108);
        if (trash) {
            hint->set_text(unreadable ? std::to_string(unreadable) + tr(" inaccessible trash entries") :
                rows.empty() ? tr("Trash is empty.") : tr("Restore opens the list for repair. Edit Name for Restore as."));
            auto restore = std::make_shared<Button>(tr("Restore"));
            restore->on_click.connect([this] { choose_trash(false, false); });
            place(restore, 12, 310, 126);
            auto rename = std::make_shared<Button>(tr("Restore as…"));
            rename->on_click.connect([this] { choose_trash(true, false); });
            place(rename, 146, 310, 144);
            auto purge = std::make_shared<Button>(tr("Delete permanently…"));
            purge->on_click.connect([this] { choose_trash(false, true); });
            place(purge, 298, 310, 230);
            place(switch_list, 12, 354, 150);
            auto images = std::make_shared<Button>(tr("Recover images…"));
            images->on_click.connect([this] {
                int i = list->selected();
                if (i < 0 || size_t(i) >= rows.size() || !rows[i].count)
                    return hint->set_text(tr("Select a readable trash entry first."));
                close();
                viewer.inspect_trash(rows[i]);
            });
            place(images, 170, 354, 240);
            set_focused_widget(name.get());
            return;
        }
        hint->set_text(unreadable ? std::to_string(unreadable) + tr(" inaccessible slots · reopen to refresh") :
            rows.empty() ? tr("No collections yet. Enter a name to save the current list.") :
            tr("Save new and Update store order, view and image edits."));
        auto button = [&](const char *title, int x, int y, int w, Library op) {
            auto control = std::make_shared<Button>(title);
            control->on_click.connect([this, op] { choose(op); });
            place(control, x, y, w);
        };
        button(tr("Open"), 12, 310, 94, Library::Open);
        button(tr("Update"), 114, 310, 94, Library::Update);
        button(tr("Rename"), 216, 310, 94, Library::Rename);
        button(tr("Delete"), 318, 310, 94, Library::Remove);
        button(tr("Save new"), 420, 310, 108, Library::Create);
        auto organize = std::make_shared<Button>(tr("Organize…"));
        organize->on_click.connect([this] { choose(Library::Open, true); });
        place(organize, 12, 354, 132);
        auto merge = std::make_shared<Button>(tr("Merge…"));
        merge->on_click.connect([this] {
            int i = list->selected();
            if (!viewer.current_ || !viewer.current_->collection)
                return hint->set_text(tr("Open a collection first, then select another to merge."));
            if (i < 0 || size_t(i) >= rows.size() || !rows[i].count)
                return hint->set_text(tr("Select a readable collection to append."));
            close();
            viewer.preview_merge(rows[i]);
        });
        place(merge, 152, 354, 112);
        auto undo = std::make_shared<Button>(tr("Undo merge"));
        undo->set_enabled(viewer.can_undo_merge());
        undo->on_click.connect([this] {
            if (!viewer.can_undo_merge()) return;
            close();
            viewer.apply_layout(viewer.merge_undo_);
        });
        place(undo, 272, 354, 140);
        auto paste = std::make_shared<Button>(tr("Paste files…"));
        paste->on_click.connect([this] {
            if (!viewer.current_ || !viewer.current_->collection)
                return hint->set_text(tr("Open a collection first to append clipboard files."));
            close();
            viewer.paste_files();
        });
        place(paste, 12, 398, 122);
        auto resume = std::make_shared<Button>(tr("Resume history"));
        resume->on_click.connect([this] {
            close();
            Versions::show_for(viewer, NamedList{-1, "Resume list"});
        });
        place(resume, 140, 398, 142);
        auto versions = std::make_shared<Button>(tr("Versions…"));
        versions->on_click.connect([this] {
            int i = list->selected();
            if (i < 0 || size_t(i) >= rows.size() || !rows[i].count)
                return hint->set_text(tr("Select a readable collection first."));
            close();
            Versions::show_for(viewer, rows[i]);
        });
        place(versions, 288, 398, 126);
        place(switch_list, 420, 398, 108);
        auto pack = std::make_shared<Button>(tr("Export project…"));
        pack->on_click.connect([this] {
            int i = list->selected();
            if (i < 0 || size_t(i) >= rows.size() || !rows[i].count)
                return hint->set_text(tr("Select a saved collection to export with its originals."));
            close();
            viewer.export_project(rows[i]);
        });
        place(pack, 12, 442, 144);
        int x = 164;
        for (auto mode : {ProjectMode::Open, ProjectMode::Import, ProjectMode::Recover}) {
            auto control = std::make_shared<Button>(mode == ProjectMode::Open ? tr("Open project…") :
                mode == ProjectMode::Import ? tr("Import…") : tr("Recover…"));
            control->on_click.connect([this, mode] { close(); viewer.choose_project(mode); });
            int width = mode == ProjectMode::Open ? 136 : 106;
            place(control, x, 442, width);
            x += width + 8;
        }
        set_focused_widget(name.get());
    }

    static std::string label(const NamedList &row) {
        return row.name.empty() ? tr("Damaged collection #") + std::to_string(row.slot + 1) : row.name;
    }

    void choose_trash(bool rename, bool purge) {
        int i = list->selected();
        if (i < 0 || size_t(i) >= rows.size()) return hint->set_text(tr("Select a trash entry first."));
        auto row = rows[i];
        if (!purge && !row.count) return hint->set_text(tr("Cannot restore damaged collection data."));
        auto target = rename ? ProfileIO::trim(name->text()) : row.name;
        if (!purge && !valid_name(target)) return hint->set_text(tr("Enter a valid name of 1–80 bytes."));
        close();
        auto apply = [owner = &viewer, row, target, purge] {
            if (owner->closing_ || owner->refresh_blocked() || owner->profile_busy_ || !owner->worker_available()) return;
            if (owner->pending_profile_) return owner->resolve_profile(false);
            try {
                auto task = std::make_shared<ProfileTask>();
                task->operation = purge ? Library::Purge : Library::Restore;
                task->action = ProfileTask::Action::Save;
                task->archived = row;
                task->session->named.name = target;
                task->ticket = owner->worker_ticket();
                task->revision = owner->worker_revision();
                owner->submit_profile(task);
            } catch (const std::bad_alloc &) { owner->fail(tr("Trash"), tr("Not enough memory")); }
        };
        if (purge) viewer.confirm_->present(tr("Permanently delete saved edits?"), label(row) + " · #" +
            std::to_string(row.slot + 1) + tr("\nThis cannot be undone. Images stay on disk."), tr("Delete forever"), apply);
        else apply();
    }

    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) close();
    }

    void organize_list(const NamedList &row) try {
        if (!viewer.worker_available()) return;
        if (viewer.pending_profile_) { viewer.resolve_profile(false); return; }
        auto draft = std::make_shared<Draft>();
        draft->read.operation = Library::Open;
        draft->read.session->named = row;
        draft->read.ticket = viewer.worker_ticket();
        draft->read.revision = viewer.worker_revision();
        viewer.dispatch([draft] { return draft->load(); }, [owner = &viewer, draft](int error) {
            owner->profile_busy_ = false;
            owner->update();
            if (!owner->session_current(draft->read.ticket) || draft->read.revision != owner->worker_revision() ||
                owner->refresh_blocked()) return;
            if (error) {
                owner->fail(tr("Collections"), error == EEXIST ? tr("Collection changed; reopen Collections") :
                            tr("Cannot preview collection; reopen Collections"));
                return;
            }
            owner->library_window_ = std::make_shared<Organizer>(*owner, draft);
            owner->library_window_->show();
        });
        ++viewer.profile_generation_;
        viewer.profile_busy_ = true;
        viewer.update();
    } catch (const std::bad_alloc &) { viewer.fail(tr("Collections"), tr("Not enough memory to preview collection")); }

    void choose(Library op, bool organize = false) {
        NamedList row;
        if (op != Library::Create) {
            int i = list->selected();
            if (i < 0 || size_t(i) >= rows.size() || (!rows[i].count && op != Library::Remove)) {
                hint->set_text(tr("Select a collection first."));
                return;
            }
            row = rows[i];
            // Refreshing the catalog is not approval to overwrite a newer
            // revision with the stale contents still on this canvas.
            const auto &opened = viewer.opened_list_;
            if (op == Library::Update && opened.slot == row.slot && !exact(opened.version, row.version))
                row = opened;
        }
        if (op == Library::Create || op == Library::Rename) {
            row.name = ProfileIO::trim(name->text());
            if (!valid_name(row.name)) { hint->set_text(tr("Enter a name of 1–80 bytes without control characters.")); return; }
            for (const auto &other : rows) {
                if (row.name == other.name) { hint->set_text(tr("Choose a different name.")); return; }
            }
        }
        close();
        viewer.stop_slides();
        if (viewer.refresh_blocked() || viewer.profile_busy_) return;
        if (organize) return organize_list(row);
        auto apply = [owner = &viewer, row, op] { owner->save_collection(op == Library::Remove, op, row); };
        if (op == Library::Remove)
            viewer.confirm_->present(tr("Move collection to Trash?"), label(row) + tr("\nImages stay on disk."), tr("Move to Trash"), apply);
        else if (op == Library::Update)
            viewer.confirm_->present(tr("Replace saved collection?"), label(row) + tr("\nSave the current list, view and edits."),
                                     tr("Update"), apply);
        else apply();
    }
};

void ImageViewerWindow::show_collections(std::vector<NamedList> catalog, unsigned unreadable, bool trash) {
    library_window_ = std::make_shared<LibraryWindow>(*this, std::move(catalog), unreadable, trash);
    library_window_->show();
}

void ImageViewerWindow::browse_collections(bool trash) try {
    stop_slides();
    if (refresh_blocked() || profile_busy_ || !worker_available()) return;
    if (pending_profile_) { resolve_profile(false); return; }
    auto task = std::make_shared<ProfileTask>();
    task->operation = trash ? Library::Trash : Library::Browse;
    task->resume = true;
    task->ticket = worker_ticket();
    task->revision = worker_revision();
    submit_profile(task);
} catch (const std::bad_alloc &) { fail(tr("Collections"), tr("Not enough memory to load collections")); }

std::shared_ptr<const ImageViewerWindow::SessionEdit> ImageViewerWindow::collection_edit(const History &history) const {
    if (!history.last) return {};
    auto edit = std::make_shared<SessionEdit>();
    edit->reference = current_->original.oriented_size();
    edit->cursor = history.cursor;
    edit->frames.assign(history.states.begin(), history.states.begin() + history.last + 1);
    return edit;
}

void ImageViewerWindow::collection_saved() {
    if (can_undo_merge()) {
        merge_undo_->dirty = true;
        merge_undo_->pending.clear();
        merge_undo_->exported.clear();
    }
    collection_dirty_ = unsaved_ = false;
    current_->saved_frame = painted_.frame();
    if (current_->collection || !pending_sync_) checkpoint(true);
    update_title();
}

void ImageViewerWindow::save_collection(bool clear, Library operation, NamedList named) try {
    if (closing_ || refresh_blocked() || profile_busy_ || !worker_available()) return;
    if (pending_profile_) { resolve_profile(false); return; }
    if (operation == Library::Legacy && !profile_base_) { fail(tr("collection"), tr("Cannot verify profile; retry Resume")); return; }
    auto task = std::make_shared<ProfileTask>();
    task->operation = operation;
    task->action = clear ? ProfileTask::Action::Clear : ProfileTask::Action::Save;
    task->clear = clear;
    task->base = profile_base_;
    task->ticket = worker_ticket();
    task->revision = worker_revision();
    auto &session = *task->session;
    session.named = std::move(named);
    if (operation == Library::Open) {
        task->action = ProfileTask::Action::Read;
        task->resume = true;
    } else if (!clear && operation != Library::Rename) {
        if (!current_ || current_->detached()) { fail(tr("collection"), tr("Open an image from disk first")); return; }
        task->saves_canvas = true;
        session.view = view_;
        session.edit_generation = edit_generation_;
        if (current_->collection) {
            if (current_->collection->size() > max_files) { fail(tr("collection"), tr("Too many images")); return; }
            task->selection = current_->collection;
            session.active = current_->position;
        } else {
            auto parent = current_->single_choice ? current_->single_choice->front().parent : current_->source_parent;
            if (!parent.inode) { fail(directory_, tr("Cannot identify folder")); return; }
            if (operation != Library::Legacy && folder_order_.size() > 1) {
                if (folder_order_.size() > max_files) { fail(tr("collection"), tr("Too many images")); return; }
                task->folder_selection = true;
                session.active = folder_order_.size();
                for (auto *path : folder_order_) {
                    if (*path == current_file_) {
                        session.active = session.files.size();
                        session.files.push_back({{current_file_, displayed_.token(), parent}, displayed_});
                    } else session.files.push_back({{*path, {}, parent}, {}});
                }
                if (session.active == session.files.size()) { fail(directory_, tr("Current image missing from folder")); return; }
            } else session.files.push_back({{current_file_, displayed_.token(), parent}, displayed_});
            session.files[session.active].edit = collection_edit(painted_.history);
        }
    }
    // A fresh nonce even for an empty list makes a clear visible to stale windows.
    submit_profile(task);
} catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to save")); }

void ImageViewerWindow::resume_collection(bool startup) {
    if (closing_ || refresh_blocked() || profile_busy_ || !worker_available()) return;
    if (pending_profile_) { resolve_profile(false); return; }
    read_profile(true, startup);
}

std::string ImageViewerWindow::Session::report() const {
    std::string result = named.name;
    if (damaged_edits) {
        if (!result.empty()) result += " · ";
        result += tr("Damaged image edits ignored");
    }
    if (repaired) {
        if (!result.empty()) result += " · ";
        result += (named.slot == temporary_selection ? tr("Located for this open: ") : tr("Repaired and saved: ")) +
                  std::to_string(repaired);
    }
    if (!skipped.empty()) {
        if (!result.empty()) result += " · ";
        result += tr("Skipped ") + std::to_string(skipped.size()) + ": " + files[*skipped.begin()].path;
    }
    return result;
}

namespace {
std::string folder_of(const std::string &path) {
    return path.substr(0, std::max<size_t>(1, path.rfind('/')));
}
} // namespace

bool ImageViewerWindow::Session::probe(size_t index, const std::string &path, const file_version_t *folder) {
    Snapshot named, parent;
    struct stat st{};
    if (path.empty() || path.front() != '/' || path.size() > max_path || stat(path.c_str(), &st) ||
        !S_ISREG(st.st_mode) || !parent.lookup(folder_of(path), true) || (folder && !parent.matches_token(*folder)) ||
        !named.lookup(path) || !S_ISREG(named.info.st_mode) || !named.token().inode || !parent.token().inode) return false;
    auto &entry = files[index];
    const bool same_image = named.matches_token(entry.version);
    const bool approved = same_image && entry.version.changes == named.version.changes &&
                          (!entry.pinned.info.st_mode || entry.pinned.matches(named));
    const bool replaced = !same_image || !parent.matches_token(entry.parent);
    const bool changed = replaced || !approved;
    Entry candidate{{path, named.token(), parent.token()}, named};
    if (approved) candidate.edit = entry.edit;
    if (folder || changed) changes.push_back({index, std::move(candidate), replaced, changed});
    else entry = std::move(candidate);
    return true;
}

// Runs on the decoder thread. No pixels (including thumbnails) are requested
// until the UI has accepted or removed each changed slot.
void ImageViewerWindow::Session::inspect(const std::atomic<uint64_t> &generation) {
    if (inspected) return; // A canvas resize can resubmit the same document.
    for (size_t i = 0; i < files.size(); ++i) {
        if (generation != ticket) return;
        if (!probe(i, files[i].path)) missing.insert(i);
    }
    inspected = true;
}

// A picker file anchors the destination directory. Only direct siblings
// from the same saved directory participate; never do a global prefix swap.
int ImageViewerWindow::Session::locate(const FilePicker::OpenFile &choice, bool group) {
    if (choice.path.empty() || choice.path.front() != '/' || !choice.parent.inode) return EINVAL;
    const auto first = *missing.begin();
    const auto source = folder_of(files[first].path);
    auto destination = folder_of(choice.path);
    if (destination != "/") destination += '/';
    Snapshot anchor;
    if (!anchor.lookup(choice.path) || !S_ISREG(anchor.info.st_mode) || !anchor.matches_choice(choice)) return EIO;
    for (auto i : missing) {
        const auto &old = files[i].path;
        if (folder_of(old) != source) continue;
        const auto path = group ? destination + old.substr(old.rfind('/') + 1) : choice.path;
        if (probe(i, path, &choice.parent) && path == choice.path && !changes.back().candidate.pinned.matches(anchor))
            return EIO;
        if (!group) break;
    }
    Snapshot after;
    if (!after.lookup(choice.path) || !after.matches(anchor) || !after.matches_choice(choice)) return EIO;
    return 0;
}

void ImageViewerWindow::Session::accept(Match &match) {
    repaired += missing.erase(match.index);
    files[match.index] = std::move(match.candidate);
}

void ImageViewerWindow::choose_repair(const std::shared_ptr<Session> &session, bool group) try {
    if (refresh_blocked() || profile_busy_ || !session_current(session->ticket)) return;
    const auto &old = session->files[*session->missing.begin()].path;
    picker_ = std::make_shared<FilePicker>(group ? tr("Choose any file in the new folder") : tr("Locate ") + filename_only(old),
                                          false, "", this);
    picker_->set_multiple(true); // on_paths supplies the verified file and folder tokens.
    picker_->on_paths.connect([this, session, group](const Collection &choices) {
        if (choices.size() != 1) { fail(tr("collection"), tr("Select one file · Resume to retry")); return; }
        if (refresh_blocked() || profile_busy_ || !session_current(session->ticket) ||
            session->profile_generation != profile_generation_ || session->edit_generation != edit_generation_) return;
        try {
            dispatch([session, group, choice = choices.front()] { return session->locate(choice, group); },
                [this, session, revision = worker_revision()](int error) {
                    profile_busy_ = false;
                    update();
                    if (refresh_blocked() || !session_current(session->ticket) || revision != worker_revision()) return;
                    if (error) { fail(tr("collection"), tr("Cannot verify selection · Resume to retry")); return; }
                    auto count = session->changes.size();
                    auto changed = std::count_if(session->changes.begin(), session->changes.end(),
                                                 [](const auto &match) { return match.changed; });
                    if (!count) {
                        confirm_->present(tr("No matching images"), tr("Check the folder or locate a renamed file."),
                                          tr("Try again"), [this, session] { review_collection(session); });
                        return;
                    }
                    auto summary = std::to_string(count) + tr(" found · ") + std::to_string(changed) +
                        tr(" changed/replaced · ") + std::to_string(session->missing.size() - count) + tr(" missing");
                    const auto lost = std::count_if(session->changes.begin(), session->changes.end(),
                        [&](const auto &match) { return session->files[match.index].edit && !match.candidate.edit; });
                    if (lost) summary += "\n" + std::to_string(lost) + tr(" will lose saved edits and history.");
                    confirm_->present(tr("Repair saved paths?"), summary + "\n" + session->changes.front().candidate.path,
                        changed ? tr("Approve all") : tr("Use matches"), [this, session] {
                            for (auto &match : session->changes) session->accept(match);
                            session->changes.clear();
                            review_collection(session);
                        }, tr("Review each"), [this, session] { review_collection(session); });
                });
            profile_busy_ = true;
            update();
        } catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to check paths")); }
    });
    picker_->show();
} catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to locate images")); }

void ImageViewerWindow::review_collection(const std::shared_ptr<Session> &session) try {
    if (!session_current(session->ticket) || session->profile_generation != profile_generation_ ||
        session->edit_generation != edit_generation_ || refresh_blocked() || profile_busy_) return;
    if (session->cursor < session->changes.size()) {
        auto &match = session->changes[session->cursor];
        confirm_->present(match.replaced ? tr("Image or folder replaced") : match.changed ? tr("Saved image changed") : tr("Moved image"),
            session->files[match.index].path + tr("\nUse: ") + match.candidate.path +
                (session->files[match.index].edit && !match.candidate.edit ? tr("\nInclude without previous edits and history?") : ""), tr("Include"),
            [this, session] { session->accept(session->changes[session->cursor++]); review_collection(session); }, tr("Skip"),
            [this, session, index = match.index] {
                ++session->cursor;
                session->missing.erase(index);
                session->skipped.insert(index);
                review_collection(session);
            });
        return;
    }
    session->cursor = 0;
    session->changes.clear();
    if (!session->missing.empty()) {
        const auto &path = session->files[*session->missing.begin()].path;
        confirm_->present(tr("Missing images: ") + std::to_string(session->missing.size()),
            path + tr("\nFind this file or match names in a new folder."), tr("Locate"), [this, session] {
                confirm_->present(tr("Locate missing image"), session->files[*session->missing.begin()].path +
                    tr("\nFor a folder, select any file inside it."), tr("New folder"), [this, session] { choose_repair(session, true); },
                    tr("One file"), [this, session] { choose_repair(session, false); });
            }, tr("Skip…"), [this, session] {
                confirm_->present(tr("Skip missing images?"), session->files[*session->missing.begin()].path +
                    tr("\nSkipped paths stay in the saved list."), tr("Skip one"), [this, session] {
                        session->skipped.insert(session->missing.extract(session->missing.begin()));
                        review_collection(session);
                    }, tr("Skip all"), [this, session] {
                        session->skipped.merge(session->missing);
                        review_collection(session);
                    });
            });
        return;
    }
    if (session->restore_target) {
        const auto &target = *session->restore_target;
        bool replace = target.slot >= 0 || session->resume_target;
        confirm_->present(replace ? tr("Replace current collection?") : tr("Restore as new collection?"),
            target.name + " · " + std::to_string(session->files.size()) + tr(" images\n") +
            (replace ? tr("The current version will be archived.") : tr("The current collection will be kept.")) +
            (session->damaged_edits ? tr("\nOnly intact edits will be restored.") : "") +
            (session->skipped.empty() ? "" : tr("\nSkipped paths stay saved for later review.")),
            replace ? tr("Update") : tr("Create"), [this, session, replace] {
                if (refresh_blocked() || profile_busy_ || pending_profile_ || !session_current(session->ticket) ||
                    session->profile_generation != profile_generation_ || session->edit_generation != edit_generation_) return;
                try {
                    auto task = std::make_shared<ProfileTask>();
                    task->operation = session->resume_target ? Library::Legacy : replace ? Library::Update : Library::Create;
                    task->base = std::move(session->resume_target);
                    task->action = ProfileTask::Action::Save;
                    task->ticket = session->ticket;
                    task->revision = worker_revision();
                    task->repair = true;
                    session->named = *session->restore_target;
                    session->named.count = session->files.size();
                    session->named.position = session->active;
                    session->restore_target.reset();
                    task->session = session;
                    submit_profile(task);
                } catch (const std::bad_alloc &) { fail(tr("Versions"), tr("Not enough memory to restore")); }
            });
        return;
    }
    if (!session->repaired || session->named.slot == temporary_selection) return open_reviewed(session);
    confirm_->present(tr("Save repaired collection?"), std::to_string(session->repaired) + tr(" repaired · ") +
        std::to_string(session->skipped.size()) + tr(" skipped\nSkipped paths stay in the saved list."), tr("Save & open"),
        [this, session] {
            if (refresh_blocked() || profile_busy_ || (session->named.slot < 0 && !profile_base_) || !session_current(session->ticket) ||
                session->profile_generation != profile_generation_ || session->edit_generation != edit_generation_) return;
            try {
                auto task = std::make_shared<ProfileTask>();
                task->action = ProfileTask::Action::Save;
                task->repair = true;
                if (session->named.slot >= 0) task->operation = Library::Update;
                task->base = profile_base_;
                task->ticket = session->ticket;
                task->revision = worker_revision();
                session->lease = 0; // New profile publication nonce.
                task->session = session;
                submit_profile(task);
            } catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to save repairs")); }
        });
} catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to review")); }

void ImageViewerWindow::review_draft(const std::shared_ptr<Session> &session, size_t first) try {
    if (!session_current(session->ticket) || session->edit_generation != edit_generation_ || refresh_blocked()) return;
    if (!first) {
        session->skipped = session->missing;
        for (const auto &change : session->changes) session->skipped.insert(change.index);
        const auto available = std::count_if(session->draft.pending.begin(), session->draft.pending.end(),
            [&](size_t i) { return !session->skipped.count(i); });
        auto summary = std::to_string(available) + tr(" edited · ") + std::to_string(session->changes.size()) +
                       tr(" changed · ") + std::to_string(session->missing.size()) + tr(" missing");
        if (!session->skipped.empty()) summary += tr("\nKept for later: ") + session->files[*session->skipped.begin()].path;
        if (!available) return (void)fail(tr("No matching edited sources"), summary);
        confirm_->present(tr("Recover verified images?"), summary, tr("Recover all"), [this, session] {
            if (session_current(session->ticket) && session->edit_generation == edit_generation_ && !refresh_blocked())
                open_reviewed(session);
        }, tr("Choose edits"), [this, session] { review_draft(session, 1); });
        return;
    }
    for (auto it = session->draft.pending.lower_bound(first - 1); it != session->draft.pending.end(); ++it) {
        const auto i = *it;
        if (session->skipped.count(i)) continue;
        confirm_->present(tr("Recover edits · image ") + std::to_string(i + 1),
            session->files[i].path + tr("\nSkip keeps this image for later."), tr("Recover"),
            [this, session, i] { review_draft(session, i + 2); }, tr("Skip"), [this, session, i] {
                session->skipped.insert(i);
                review_draft(session, i + 2);
            });
        return;
    }
    open_reviewed(session);
} catch (const std::bad_alloc &) { fail(tr("recovery"), tr("Not enough memory to review edits")); }

void ImageViewerWindow::open_reviewed(const std::shared_ptr<Session> &session) {
    if (session->draft.record) {
        auto deferred = std::make_shared<std::map<size_t, Entry>>();
        std::set<size_t> pending;
        size_t live = 0;
        for (size_t i = 0; i < session->files.size(); ++i) {
            if (session->skipped.count(i)) {
                if (session->draft.pending.count(i)) deferred->emplace(live + deferred->size(), session->files[i]);
            } else {
                if (session->draft.pending.count(i)) pending.insert(live);
                ++live;
            }
        }
        if (pending.empty()) { notice_ = tr("Collection kept for later · Resume to review"); update(); return; }
        session->draft.pending.swap(pending);
        if (!deferred->empty()) session->draft.deferred = deferred;
    }
    auto files = std::make_shared<Files>();
    files->reserve(session->files.size() - session->skipped.size());
    size_t position = session->active;
    for (size_t i = 0; i < session->files.size(); ++i) {
        if (!session->skipped.count(i)) files->push_back(std::move(session->files[i]));
        else if (i < session->active) --position;
        else if (i == session->active) session->view = {};
    }
    if (files->empty()) { status_ = session->report(); update(); return; }
    if (position == files->size()) position = 0;
    start_open((*files)[position].path, files, position, OpenMode::Resume, files->size(), 0, {}, nullptr,
               !session->historical, session);
}

namespace {
constexpr unsigned slots = 32;
constexpr uint32_t legacy_magic = 0x31525653; // SVR1
constexpr uint32_t recovery_magic = 0x32525653; // SVR2
constexpr uint32_t leased_magic = 0x33525653; // SVR3: session nonce matches the locked sibling
// Only fixed-width integers on disk. The variable session contains at most
// one source identity. The payload is straight, EXIF-normalized RGBA.
struct DiskFrame { uint32_t flags, x, y, width, height; };
struct DiskSize { uint32_t width, height, nearest; };
struct LegacyHeader {
    uint32_t magic, uid, length, width, height, low, high, cursor, last;
    DiskSize applied, saved;
    DiskFrame baseline, frames[129];
    uint32_t pixels_crc;
};
static_assert(sizeof(LegacyHeader) == (16 + 130 * 5) * sizeof(uint32_t));
struct DiskEdit {
    DiskFrame frame;
    DiskSize grid;
    int64_t left, top, right, bottom;
};
struct Header {
    uint32_t magic, uid, length, width, height, low, high, cursor, last, pixels_crc;
    DiskEdit baseline, frames[129];
};
static_assert(sizeof(Header) == (10 + 130 * 16) * sizeof(uint32_t));

struct Handle {
    int fd;
    ~Handle() { if (fd >= 0) ::close(fd); }
};

bool private_file(int fd) {
    struct stat st{};
    return fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
           st.st_nlink == 1 && !(st.st_mode & 0077);
}

bool same(const file_version_t &a, const file_version_t &b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

bool exact(const file_version_t &a, const file_version_t &b) {
    return (!a.filesystem && !b.filesystem) || (same(a, b) && a.changes == b.changes);
}

template<class Byte> int transfer(int fd, Byte *data, size_t length) {
    while (length) {
        ssize_t n;
        auto chunk = std::min<size_t>(length, 65536);
        if constexpr (std::is_const_v<Byte>) n = write(fd, data, chunk);
        else n = read(fd, data, chunk);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        length -= n;
        data += n;
    }
    return 0;
}
} // namespace

struct ImageViewerWindow::Project {
    static constexpr const char *manifest = "manifest.svproject";
    NamedList row;
    FilePicker::SaveTarget target;
    Base base;
    ProjectMode mode{ProjectMode::Open};
    struct Original {
        size_t first, references;
        off_t size;
        uint32_t digest;
        std::string issue;
        Entry verified;
    };
    std::vector<Original> originals;
    std::vector<size_t> original_for;
    Base replacement_root;
    std::shared_ptr<Project> review;
    std::optional<FilePicker::OpenFile> replacement;
    size_t selected{};
    uint64_t ticket{};
    std::atomic<ListExport::Phase> phase{ListExport::Reviewing};
    std::shared_ptr<Session> session = std::make_shared<Session>();
    std::string message, manifest_path;
    file_version_t manifest_version{};

    // Only remove files we created, using their last descriptor versions.
    struct Stage {
        std::string root;
        file_version_t identity{};
        Handle directory{-1};
        std::vector<std::pair<std::string, file_version_t>> created;
        ~Stage() {
            if (!identity.filesystem) return;
            for (auto i = created.rbegin(); i != created.rend(); ++i)
                if (i->second.filesystem) szpont_publish_file(i->first.c_str(), nullptr, 0, &i->second, nullptr);
            file_version_t now{};
            if (!szpont_lversion(root.c_str(), &now) && same(identity, now))
                szpont_publish_tree(root.c_str(), nullptr, &now, nullptr, 0);
        }
        template<class Write> int add(const std::string &leaf, Write write) {
            created.emplace_back(root + '/' + leaf, file_version_t{});
            int fd = openat(directory.fd, leaf.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd < 0) return errno;
            int error = write(fd);
            if (!error && fsync(fd)) error = errno;
            if (fversion(fd, &created.back().second) && !error) error = errno;
            if (::close(fd) && !error) error = errno;
            return error;
        }
    };

    int stream(int in, int out, off_t size, uint32_t &crc) const {
        unsigned char buffer[32768];
        crc = 0;
        while (size > 0) {
            if (phase == ListExport::Cancelled) return ECANCELED;
            size_t n = std::min<off_t>(size, sizeof buffer);
            if (int error = transfer(in, buffer, n)) return error;
            crc = crc32(crc, buffer, n);
            if (out >= 0) {
                if (int error = transfer(out, static_cast<const unsigned char *>(buffer), n)) return error;
            }
            size -= n;
        }
        return 0;
    }

    bool current(const Session &list) const {
        if (!base->matches(manifest_path, manifest_version)) return false;
        for (const auto &entry : list.files)
            if (phase == ListExport::Cancelled || !base->matches(entry.path, entry.version)) return false;
        return base->current();
    }

    int verify(Original &original, Entry candidate) {
        Handle file{candidate.base->open_image(candidate.path)};
        if (!candidate.pinned.capture(file.fd)) {
            struct stat st{};
            original.issue = tr("Unreadable or unsafe");
            if (lstat(candidate.path.c_str(), &st)) {
                if (errno == ENOENT) original.issue = tr("Missing");
            } else if (S_ISLNK(st.st_mode)) original.issue = tr("Link blocked");
            return EINVAL;
        }
        if (replacement && !candidate.pinned.matches_choice(candidate)) {
            original.issue = tr("Selection changed");
            return EAGAIN;
        }
        if (candidate.pinned.info.st_size != original.size) {
            original.issue = tr("Wrong size");
            return EINVAL;
        }
        uint32_t digest;
        if (int error = stream(file.fd, -1, original.size, digest)) {
            original.issue = tr("Read error");
            return error;
        }
        if (digest != original.digest) {
            original.issue = tr("Checksum mismatch");
            return EIO;
        }
        if (!candidate.base->matches(candidate.path, candidate.pinned.version)) {
            original.issue = tr("Changed during review");
            return EAGAIN;
        }
        candidate.version = candidate.pinned.token();
        original.verified = std::move(candidate);
        original.issue.clear();
        return 0;
    }

    int check_replacement() {
        auto &original = review->originals[selected];
        Original checked = original;
        Entry candidate{*replacement};
        // Walk every component of the picker path without following links.
        if (!review->replacement_root) {
            auto root = std::make_shared<PortableCollection>();
            if (!root->pin("/")) return EAGAIN;
            review->replacement_root = std::move(root);
        }
        candidate.base = review->replacement_root;
        if (int error = verify(checked, std::move(candidate))) {
            message = tr("Replacement rejected: ") + checked.issue;
            return error;
        }
        original = std::move(checked);
        return 0;
    }

    // Validate the complete manifest, including duplicate stamps, before any image I/O.
    int load(const std::string *expected = nullptr) {
        if (mode == ProjectMode::Recover && !base->direct_directory()) {
            message = tr("Choose the project folder without symbolic links");
            return EINVAL;
        }
        message = tr("Missing or invalid project manifest");
        if (!base->resolve(manifest, manifest_path)) return EINVAL;
        Handle input{base->open_image(manifest_path)};
        Snapshot stamp;
        if (!stamp.capture(input.fd) || stamp.info.st_size < 10 || stamp.info.st_size > off_t(max_named)) return EINVAL;
        manifest_version = stamp.version;
        std::string bytes(stamp.info.st_size, '\0');
        if (int error = transfer(input.fd, bytes.data(), bytes.size())) return error;
        if (expected && bytes != *expected) return EIO;
        uint32_t crc;
        memcpy(&crc, bytes.data() + bytes.size() - 4, 4);
        size_t length = uint8_t(bytes[4]);
        if (bytes.compare(0, 4, "SVJ1") || length + 9 >= bytes.size() || crc != checksum(bytes, bytes.size() - 4))
            return EINVAL;
        auto &list = *session;
        list.named.name = bytes.substr(5, length);
        std::vector<uint32_t> digests;
        if (!valid_name(list.named.name) || !list.decode(bytes.substr(5 + length, bytes.size() - length - 9), false, &digests) ||
            list.damaged_edits || list.files.empty()) return EINVAL;
        list.lease = 0;
        list.named.count = list.files.size();
        list.named.position = list.active;
        Snapshot folder;
        if (!folder.lookup(base->root(), true) || !base->current()) return EAGAIN;
        std::map<std::string, size_t> seen;
        for (size_t i = 0; i < list.files.size(); ++i) {
            if (phase == ListExport::Cancelled) return ECANCELED;
            auto &entry = list.files[i];
            auto leaf = entry.path;
            if (leaf == manifest || !base->resolve(leaf, entry.path)) return EINVAL;
            off_t size = entry.pinned.info.st_size;
            auto [it, first] = seen.emplace(leaf, originals.size());
            if (first) originals.push_back({i, 0, size, digests[i], {}, {}});
            auto &original = originals[it->second];
            if (original.size != size || original.digest != digests[i]) return EINVAL;
            ++original.references;
            original_for.push_back(it->second);
            entry.parent = folder.token();
            entry.base = base;
        }
        message.clear();
        if (!base->matches(manifest_path, manifest_version)) return EAGAIN;
        for (auto &original : originals) {
            if (phase == ListExport::Cancelled) return ECANCELED;
            const auto &entry = list.files[original.first];
            if (int error = verify(original, entry)) {
                if (mode == ProjectMode::Recover && error != ECANCELED) continue;
                message = original.issue + ": " + base->relative(entry.path);
                return error;
            }
        }
        if (mode == ProjectMode::Recover) return base->matches(manifest_path, manifest_version) ? 0 : EAGAIN;
        for (size_t i = 0; i < list.files.size(); ++i) {
            auto &entry = list.files[i];
            entry.pinned = originals[original_for[i]].verified.pinned;
            entry.version = entry.pinned.token();
        }
        return current(list) ? 0 : EAGAIN;
    }

    // Keep a small immutable manifest and pinned source versions rather than
    // retaining every original in memory. Recheck each digest while copying.
    struct Plan {
        Files inputs, records;
        std::vector<size_t> owners;
        std::vector<uint32_t> digests;
        std::string bytes;
        uint64_t total{};
    };
    std::shared_ptr<const Plan> plan;
    std::string capacity;
    bool confirmed{};

    int recover() {
        if (!review->base->matches(review->manifest_path, review->manifest_version)) return EAGAIN;
        const auto &list = *review->session;
        row.name = list.named.name;
        Session source;
        std::vector<uint32_t> expected;
        for (size_t i = 0; i < list.files.size(); ++i) {
            if (phase == ListExport::Cancelled) return ECANCELED;
            const auto &original = review->originals[review->original_for[i]];
            if (!original.issue.empty()) continue;
            if (i < list.active) ++source.active;
            if (i == list.active) source.view = list.view;
            source.files.push_back(original.verified);
            source.files.back().edit = list.files[i].edit;
            expected.push_back(original.digest);
        }
        if (source.files.empty()) return EINVAL;
        source.active = std::min(source.active, source.files.size() - 1);
        return prepare(source, &expected);
    }

    int save() {
        ProfileTask read;
        read.operation = Library::Open;
        read.session->named = row;
        message = tr("Saved collection changed or damaged; reopen Collections");
        if (int error = read.run()) return error;
        auto &source = *read.session;
        if (source.damaged_edits) return EINVAL;
        message.clear();
        return prepare(source);
    }

    int prepare(const Session &source, const std::vector<uint32_t> *checks = nullptr) {
        auto next = std::make_shared<Plan>();
        next->inputs = source.files;
        auto &records = next->records;
        records = source.files;
        auto &digests = next->digests;
        digests.resize(records.size());
        // Leaf names must not change when redirecting to a longer path.
        constexpr size_t leaf_limit = 96;
        std::map<std::tuple<uint64_t, uint64_t, uint64_t>, size_t> unique;
        for (size_t i = 0; i < records.size(); ++i) {
            if (phase == ListExport::Cancelled) return ECANCELED;
            auto &record = records[i];
            Snapshot now;
            if (record.audit(now) != Entry::Valid || now.info.st_size <= 0) {
                message = tr("Missing or changed original: ") + record.path;
                return EAGAIN;
            }
            record.pinned = now;
            auto token = now.token();
            auto [it, first] = unique.emplace(std::make_tuple(token.filesystem, token.inode, token.generation), i);
            next->owners.push_back(it->second);
            if (!first) {
                if (!records[it->second].pinned.matches(now)) return EAGAIN;
                record.path = records[it->second].path;
                digests[i] = digests[it->second];
                continue;
            }
            if (uint64_t(now.info.st_size) > UINT64_MAX - next->total) return EOVERFLOW;
            next->total += now.info.st_size;
            Handle in{record.base ? record.base->open_image(record.path) :
                      open(record.path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY)};
            Snapshot stamp;
            if (!stamp.capture(in.fd) || !now.matches(stamp)) return EAGAIN;
            if (int error = stream(in.fd, -1, now.info.st_size, digests[i])) return error;
            if (!stamp.capture(in.fd) || !now.matches(stamp)) return EAGAIN;
            auto leaf = record.path.substr(record.path.rfind('/') + 1);
            auto prefix = std::to_string(i + 1) + "-";
            if (leaf.size() + prefix.size() > leaf_limit) leaf.erase(0, leaf.size() + prefix.size() - leaf_limit);
            record.path = prefix + leaf;
        }
        if (checks && digests != *checks) return EAGAIN;
        auto &bytes = next->bytes;
        if (!source.encode(bytes, &records, &digests)) return E2BIG;
        bytes.insert(0, "SVJ1" + std::string(1, char(row.name.size())) + row.name);
        auto crc = checksum(bytes, bytes.size());
        bytes.append(reinterpret_cast<const char *>(&crc), sizeof crc);
        if (bytes.size() > UINT64_MAX - next->total) return EOVERFLOW;
        next->total += bytes.size();
        plan = std::move(next);
        return 0;
    }

    bool source_current() const {
        if (review) return review->base->direct_directory() &&
            review->base->matches(review->manifest_path, review->manifest_version);
        file_version_t token{};
        auto path = ProfileIO::profile_directory() + "/" + slot_name(row.slot) + ".conf";
        return !szpont_lversion(path.c_str(), &token) && exact(token, row.version);
    }

    int publish() {
        message.clear();
        if (target.version) return EEXIST;
        if (!source_current()) {
            message = tr("Saved collection changed or damaged; reopen Collections");
            return EAGAIN;
        }
        if (target.conflict()) return EEXIST;
        auto folder = folder_of(target.path);
        Handle parent{open(folder.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
        file_version_t parent_stamp{};
        if (parent.fd < 0 || fversion(parent.fd, &parent_stamp) || !same(parent_stamp, target.parent)) return EAGAIN;
        const auto &records = plan->records;
        const auto &bytes = plan->bytes;
        ExportCapacity disk(folder);
        disk.original(1); // directory inode and initial block
        disk.original(bytes.size());
        size_t longest = strlen(manifest);
        for (size_t i = 0; i < records.size(); ++i) {
            if (phase == ListExport::Cancelled) return ECANCELED;
            Snapshot now;
            if (plan->inputs[i].audit(now) != Entry::Valid || !records[i].pinned.matches(now)) {
                message = tr("Missing or changed original: ") + plan->inputs[i].path;
                return EAGAIN;
            }
            if (plan->owners[i] != i) continue;
            disk.original(now.info.st_size);
            longest = std::max(longest, records[i].path.size());
        }
        capacity = std::to_string(plan->total) + " B · " + disk.destination();
        Stage stage;
        uint64_t nonce;
        if (getentropy(&nonce, sizeof nonce)) return errno;
        stage.root = folder + (folder == "/" ? "" : "/") + ".sv-project-" + std::to_string(nonce);
        if (std::max(stage.root.size(), target.path.size()) + 1 + longest >= 256) return ENAMETOOLONG;
        if (disk.insufficient()) return ENOSPC;
        if (!confirmed) return 0;
        if (stage.root == target.path || target.conflict()) return EAGAIN;
        if (szpont_stage(stage.root.c_str(), nullptr, &stage.identity)) return errno;
        stage.directory.fd = open(stage.root.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        file_version_t directory{};
        if (stage.directory.fd < 0 || fversion(stage.directory.fd, &directory) || !same(directory, stage.identity)) return EAGAIN;
        for (size_t i = 0; i < records.size(); ++i) {
            if (phase == ListExport::Cancelled) return ECANCELED;
            if (plan->owners[i] != i) continue;
            const auto &entry = plan->inputs[i];
            Handle in{entry.base ? entry.base->open_image(entry.path) :
                      open(entry.path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY)};
            Snapshot before, after;
            if (!before.capture(in.fd) || !records[i].pinned.matches(before)) return EAGAIN;
            uint32_t digest{};
            int error = stage.add(records[i].path, [&](int fd) { return stream(in.fd, fd, before.info.st_size, digest); });
            if (error) return error;
            if (!after.capture(in.fd) || !before.matches(after) || digest != plan->digests[i]) return EAGAIN;
        }
        if (int error = stage.add(manifest, [&](int fd) { return transfer(fd, bytes.c_str(), bytes.size()); })) return error;
        if (fsync(stage.directory.fd)) return errno;
        base = std::make_shared<PortableCollection>();
        session = std::make_shared<Session>();
        originals.clear();
        original_for.clear();
        if (!base->pin(stage.root, &stage.identity)) return EAGAIN;
        if (int error = load(&bytes)) return error;

        // Bind the short final identity sweep to a no-replace directory rename.
        auto epoch = szpont_tree_epoch();
        if (!source_current()) return EAGAIN;
        if (fversion(parent.fd, &parent_stamp) || !same(parent_stamp, target.parent) ||
            fversion(stage.directory.fd, &directory) || !same(directory, stage.identity)) return EAGAIN;
        for (size_t i = 0; i < records.size(); ++i) {
            if (phase == ListExport::Cancelled) return ECANCELED;
            Snapshot now;
            if (plan->inputs[i].audit(now) != Entry::Valid || !records[i].pinned.matches(now)) return EAGAIN;
        }
        for (const auto &file : stage.created) {
            if (phase == ListExport::Cancelled) return ECANCELED;
            if (!base->matches(file.first, file.second)) return EAGAIN;
        }
        auto expected = ListExport::Reviewing;
        if (!phase.compare_exchange_strong(expected, ListExport::Publishing)) return ECANCELED;
        if (szpont_publish_tree(stage.root.c_str(), target.path.c_str(), &directory, &parent_stamp, epoch)) {
            int error = errno;
            file_version_t still_staged{};
            if (!szpont_lversion(stage.root.c_str(), &still_staged) && exact(still_staged, directory) && !target.conflict())
                phase = ListExport::Reviewing;
            return error;
        }
        stage.identity = {};
        phase = ListExport::Published;
        return fsync(parent.fd) ? errno : 0;
    }
};

void ImageViewerWindow::cancel_project() {
    auto expected = ListExport::Reviewing;
    project_->phase.compare_exchange_strong(expected, ListExport::Cancelled);
}

void ImageViewerWindow::export_project(const NamedList &row) {
    stop_slides();
    if (!worker_available() || profile_busy_ || refresh_blocked()) return;
    auto job = std::make_shared<Project>();
    job->row = row;
    run_project(job);
}

void ImageViewerWindow::choose_project(ProjectMode mode) {
    stop_slides();
    if (!worker_available() || profile_busy_ || refresh_blocked()) return;
    picker_ = std::make_shared<FilePicker>(mode == ProjectMode::Import ? tr("Import project folder into Collections") :
                                           mode == ProjectMode::Recover ? tr("Recover project folder") : tr("Open project folder"),
                                           false, directory_, this);
    picker_->choose_directory().connect([this, mode](const std::string &path, file_version_t token) {
        auto job = std::make_shared<Project>();
        job->base = std::make_shared<PortableCollection>();
        if (!job->base->pin(path, &token)) return (void)fail(path, tr(PortableCollection::changed));
        job->mode = mode;
        run_project(job);
    });
    picker_->show();
}

void ImageViewerWindow::open_project(const std::string &directory, ProjectMode mode) {
    read_profile(false, true);
    auto job = std::make_shared<Project>();
    job->base = std::make_shared<PortableCollection>();
    if (!job->base->pin(directory)) return (void)fail(directory, tr(PortableCollection::changed));
    job->mode = mode;
    run_project(job);
}

void ImageViewerWindow::review_project(const std::shared_ptr<Project> &job, const std::string &hint) try {
    struct Preview : Window {
        explicit Preview(const std::string &name) : Window({ui_px(680), ui_px(448)}, tr("Recover project · ") + name) {
            set_app_id("szpontview");
        }
        void on_key_down(KeyEvent &event) override {
            if (event.keysym() == XK_Escape) close();
        }
    };
    auto window = std::make_shared<Preview>(job->session->named.name);
    auto place = [&](std::shared_ptr<Widget> widget, int x, int y, int w, int h = 32) {
        window->add_child(widget);
        widget->set_bounds({ui_px(x), ui_px(y), ui_px(w), ui_px(h)});
    };
    auto list = std::make_shared<ListBox>();
    std::vector<ListEntry> rows;
    size_t available = 0;
    const auto &files = job->session->files;
    for (size_t i = 0; i < files.size(); ++i) {
        const auto &original = job->originals[job->original_for[i]];
        std::string detail = original.issue;
        if (detail.empty()) {
            ++available;
            detail = original.verified.base == job->base ? tr("Available") : tr("Replacement");
        }
        if (original.references > 1) detail += " · " + std::to_string(original.references) + tr(" uses (#") +
            std::to_string(original.first + 1) + ")";
        if (files[i].edit) detail += tr(" · Edited");
        rows.push_back({std::to_string(i + 1) + ". " + job->base->relative(files[i].path), detail, {}});
    }
    place(std::make_shared<Label>(std::to_string(available) + tr(" of ") + std::to_string(files.size()) +
        tr(" positions ready · ") + std::to_string(job->originals.size()) + tr(" originals · Unavailable positions will be skipped")),
        12, 8, 656);
    list->set_entries(std::move(rows));
    list->set_selected(int(job->selected));
    place(list, 12, 44, 656, 310);
    auto status = std::make_shared<Label>(hint.empty() ? tr("Select a failed position to locate an exact copy for all its uses.") : hint);
    place(status, 12, 360, 656);
    auto locate = std::make_shared<Button>(tr("Locate replacement…"));
    auto save = std::make_shared<Button>(tr("Save available as new project…"));
    auto cancel = std::make_shared<Button>(tr("Cancel"));
    place(locate, 12, 402, 208);
    place(save, 228, 402, 304);
    place(cancel, 540, 402, 128);
    save->set_enabled(available != 0);
    auto weak = std::weak_ptr<Preview>(window);
    cancel->on_click.connect([weak] { if (auto ui = weak.lock()) ui->close(); });
    locate->on_click.connect([this, weak, list, status, job] {
        int i = list->selected();
        if (i < 0 || size_t(i) >= job->original_for.size() || job->originals[job->original_for[i]].issue.empty())
            return status->set_text(tr("Select an unavailable position first."));
        job->selected = i;
        picker_ = std::make_shared<FilePicker>(tr("Choose matching original"), false, job->base->root(), this);
        picker_->set_multiple(true);
        picker_->on_paths.connect([this, weak, job, status, index = job->original_for[i]](const Collection &choices) {
            auto ui = weak.lock();
            if (!ui || !ui->is_visible()) return;
            if (choices.size() != 1) return status->set_text(tr("Choose exactly one replacement."));
            auto check = std::make_shared<Project>();
            check->review = job;
            check->replacement = choices.front();
            check->selected = index;
            ui->close();
            run_project(check);
        });
        picker_->show();
    });
    save->on_click.connect([this, weak, job] {
        auto ui = weak.lock();
        if (!ui || !ui->is_visible()) return;
        auto output = std::make_shared<Project>();
        output->review = job;
        ui->close();
        run_project(output);
    });
    transfer_window_ = window;
    window->show();
} catch (const std::bad_alloc &) { fail(tr("Project"), tr("Not enough memory for recovery preview")); }

void ImageViewerWindow::run_project(const std::shared_ptr<Project> &job) try {
    if (closing_ || profile_busy_ || project_ || !worker_available()) return (void)fail(tr("Project"), tr("Viewer busy"));
    if (pending_profile_) return resolve_profile(false);
    job->ticket = worker_ticket();
    const bool exporting = job->row.slot >= 0 || (job->review && !job->replacement);
    dispatch([job, exporting] {
        if (job->replacement) return job->check_replacement();
        if (job->plan) return job->publish();
        if (job->review) return job->recover();
        if (exporting) return job->save();
        if (int error = job->load()) return error;
        if (job->mode == ProjectMode::Import) {
            std::string bytes;
            if (!job->session->encode(bytes)) return E2BIG;
        }
        return 0;
    }, [this, job, exporting](int error) {
        project_.reset();
        update();
        if (job->phase == ListExport::Cancelled) { notice_ = tr("Project operation cancelled"); return; }
        if (job->replacement) return review_project(job->review, error ?
            (job->message.empty() ? viewer_error(error) : job->message) : tr("Replacement verified for all uses."));
        if (exporting && job->plan && job->phase == ListExport::Reviewing &&
            (!error || SingleExportJournal::storage_error(error, 0) || error == ENAMETOOLONG || error == EEXIST)) {
            auto choose = [this, job] {
                auto label = job->review ? tr("Recover into a new folder") : tr("Export saved project · New folder name");
                picker_ = std::make_shared<FilePicker>(label, true, job->review ? "Recovered.svproject" : "Photos.svproject", this);
                picker_->set_save_requirements({job->plan->total});
                picker_->on_save().connect([this, job, picker = picker_.get()](const FilePicker::SaveTarget &target) {
                    picker->on_save().clear();
                    if (job->review && same(target.parent, job->review->session->files.front().parent))
                        return (void)fail(target.path, tr("Choose a new folder outside the original project."));
                    job->target = target;
                    job->confirmed = false;
                    run_project(job);
                });
                picker_->show();
            };
            if (job->target.path.empty()) return choose();
            job->confirmed = false;
            auto title = !error ? tr("Project") : error == EEXIST ? tr("Choose a new project folder name") :
                error == ENAMETOOLONG ? tr("Choose a shorter file path.") : error == ENOSPC ?
                tr("Not enough space for project") : tr("Disk quota exceeded");
            confirm_->present(title, job->capacity + "\n" + job->target.path, error ? tr("Recheck") : tr("Save"),
                [this, job, error] { job->confirmed = !error; run_project(job); }, tr("Save as…"), choose);
            return;
        }
        if (error) {
            fail(exporting ? job->target.path : job->base->root(), job->phase == ListExport::Published ?
                 tr("Project published; folder sync failed") : !job->message.empty() ? job->message :
                 error == EAGAIN ? tr("Original or project folder changed; retry") :
                 error == ENOSPC ? tr("Not enough space for project") :
                 error == E2BIG ? tr("Project exceeds collection limits") : viewer_error(error));
            return;
        }
        if (exporting) {
            notice_ = (job->review ? tr("Project recovered: ") : tr("Project exported: ")) + job->target.path;
            return;
        }
        if (job->mode == ProjectMode::Recover) return review_project(job);
        if (!session_current(job->ticket) || refresh_blocked() || profile_busy_ || pending_profile_)
            return (void)fail(tr("Project"), tr("View changed; retry"));
        auto list = job->session;
        if (job->mode == ProjectMode::Import) {
            auto task = std::make_shared<ProfileTask>();
            task->action = ProfileTask::Action::Save;
            task->operation = Library::Create;
            task->session = list;
            task->ticket = job->ticket;
            task->revision = worker_revision();
            task->validate_tree = [job](const Session &candidate) { return job->current(candidate); };
            submit_profile(task);
            return;
        }
        list->named.slot = temporary_selection;
        auto files = std::make_shared<Files>(std::move(list->files));
        start_open((*files)[list->active].path, files, list->active, OpenMode::Resume, 1, 0, {}, nullptr, false, list);
    });
    project_ = job;
    status_.clear();
    notice_.clear();
    update();
} catch (const std::bad_alloc &) { fail(tr("Project"), tr("Not enough memory for project")); }

int ImageViewerWindow::ListExport::save(const std::atomic<uint64_t> &generation) {
    auto cancelled = [&] { return phase == Cancelled || generation != ticket; };
    if (cancelled()) return ECANCELED;
    if (base && !base->current()) return EAGAIN;
    if (target.conflict()) return EAGAIN;
    const auto &path = target.path;
    if (path.empty() || path.front() != '/' || !target.parent.filesystem) return EINVAL;
    auto folder = folder_of(path);
    Handle directory{open(folder.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
    if (directory.fd < 0) return errno;
    file_version_t parent{};
    if (fversion(directory.fd, &parent) || !same(parent, target.parent)) return EAGAIN;
    if (target.version) {
        struct stat st{};
        if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
            !target.version->filesystem || access(path.c_str(), W_OK)) return EACCES;
    }
    std::string bytes;
    size_t count = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        if (!include[i]) continue;
        auto name = base ? base->relative(files[i].path) : files[i].path;
        if (name.empty()) return EINVAL;
        if (++count > max_files || name.size() + 1 > max_bytes - bytes.size()) return E2BIG;
        bytes.append(name).push_back('\0');
    }
    if (bytes.empty()) return EINVAL;

    // Stage relative to the picker directory. Never unlink a replacement
    // claiming the random name, even when the write failed part way through.
    std::string temporary;
    int fd = -1;
    for (int attempt = 0; attempt < 16; ++attempt) {
        uint64_t nonce;
        if (getentropy(&nonce, sizeof nonce)) return errno;
        auto leaf = ".sv-list-" + std::to_string(nonce);
        temporary = folder + (folder == "/" ? "" : "/") + leaf;
        if (temporary.size() >= 256 || path.size() >= 256) return ENAMETOOLONG;
        if (temporary == path) continue;
        fd = openat(directory.fd, leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) break;
        if (errno != EEXIST) return errno;
    }
    if (fd < 0) return EEXIST;
    file_version_t staged{};
    int error = transfer(fd, bytes.c_str(), bytes.size());
    if (!error && fsync(fd)) error = errno;
    if (fversion(fd, &staged) && !error) error = errno;
    if (::close(fd) && !error) error = errno;
    auto abandon = [&](int reason) {
        if (staged.filesystem) szpont_publish_file(temporary.c_str(), nullptr, 0, &staged, nullptr);
        return reason;
    };
    if (error) return abandon(error);

    // Bind the last source sweep to publication. Protect even unselected
    // slots and the names of missing images from becoming the new list.
    auto epoch = szpont_tree_epoch();
    try {
        if (target.conflict() || fversion(directory.fd, &parent) || !same(parent, target.parent))
            return abandon(EAGAIN);
        auto leaf = path.substr(path.rfind('/') + 1);
        for (size_t i = 0; i < files.size(); ++i) {
            if (cancelled()) return abandon(ECANCELED);
            const auto &entry = files[i];
            Snapshot named;
            if (entry.path == path || (target.version && (same(entry.version, *target.version) ||
                same(entry.pinned.version, *target.version)))) return abandon(EACCES);
            if (entry.path.compare(entry.path.rfind('/') + 1, std::string::npos, leaf) == 0) {
                Snapshot source_dir;
                if (same(entry.parent, parent) || (source_dir.lookup(folder_of(entry.path), true) &&
                    source_dir.matches_token(parent))) return abandon(EACCES);
            }
            if (!include[i] && !target.version) continue;
            auto state = entry.audit(named);
            if (target.version && same(named.version, *target.version)) return abandon(EACCES);
            if (include[i] && state != Entry::Valid) return abandon(EAGAIN);
            if (include[i] && base && !base->matches(entry.path, entry.version)) return abandon(EAGAIN);
        }
        if (base && !base->current()) return abandon(EAGAIN);
    } catch (const std::bad_alloc &) { return abandon(ENOMEM); }
    Phase expected = Reviewing;
    if (cancelled() || !phase.compare_exchange_strong(expected, Publishing)) return abandon(ECANCELED);
    if (szpont_publish_sibling(temporary.c_str(), path.c_str(), &staged,
                               target.version ? &*target.version : nullptr, &parent, epoch)) return abandon(errno);
    phase = Published;
    return fsync(directory.fd) ? errno : 0;
}

ImageViewerWindow::Recovery::~Recovery() {
    if (lock >= 0) ::close(lock);
    if (directory >= 0) ::close(directory);
}

// The lease lives on a stable sibling, never on the inode replaced by rename.
bool ImageViewerWindow::Recovery::acquire(unsigned slot, bool create, bool collection, bool conflict) {
    root = ProfileIO::profile_directory();
    if (root.empty()) return false;
    root += "/" + profile_name() + "-recovery";
    leaf = (conflict ? "conflict-" : collection ? "collection-" : "image-") + std::to_string(slot);
    if (root.size() + leaf.size() + 8 >= 256 || (create && !ProfileIO::make_directory(root))) return false;
    directory = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st{};
    if (directory < 0 || fstat(directory, &st) || st.st_uid != getuid() || (st.st_mode & 0077) ||
        fversion(directory, &parent)) return false;
    const auto lock_name = leaf + ".lock";
    const int flags = O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
    lock = openat(directory, lock_name.c_str(), flags);
    if (create && lock < 0 && errno == ENOENT) {
        // Never manufacture a legacy (empty) lease for orphaned data.
        for (int i = 0; i < none; ++i) {
            file_version_t v{};
            if (!szpont_lversion((root + "/" + name(i)).c_str(), &v) || errno != ENOENT) return false;
        }
        lock = openat(directory, lock_name.c_str(), flags | O_CREAT | O_EXCL, 0600);
    }
    if (!private_file(lock) || flock(lock, LOCK_EX | LOCK_NB)) return false;
    if (fversion(lock, &guard) || !guard.filesystem || !observe(files)) return false;
    bool occupied = false;
    for (auto &file : files) occupied |= !!file.version.filesystem;
    if (occupied == create || fstat(lock, &st)) return false;
    if (st.st_size && st.st_size != sizeof lease) return false;
    if (create) {
        if (getentropy(&lease, sizeof lease) || !lease || !attached() ||
            transfer(lock, reinterpret_cast<const char *>(&lease), sizeof lease) || fsync(lock) ||
            fversion(lock, &guard) || fsync(directory) || !sync_parent_directory(root)) return false;
    } else if (st.st_size && (transfer(lock, reinterpret_cast<char *>(&lease), sizeof lease) || !lease)) return false;
    return attached();
}

std::string ImageViewerWindow::Recovery::name(int i) const {
    return leaf + (i == 0 ? "" : i == 1 ? ".prev" : ".tmp");
}

bool ImageViewerWindow::Recovery::attached() const {
    file_version_t now{};
    return private_file(lock) && !fversion(lock, &now) && exact(now, guard) &&
           !szpont_lversion(root.c_str(), &now) && same(now, parent) &&
           !szpont_lversion((root + "/" + leaf + ".lock").c_str(), &now) && exact(now, guard);
}

bool ImageViewerWindow::Recovery::observe(Artifact *actual) const {
    if (!attached()) return false;
    for (int i = 0; i < none; ++i) {
        auto &v = actual[i].version;
        if (szpont_lversion((root + "/" + name(i)).c_str(), &v)) {
            if (errno != ENOENT) return false;
            v = {};
        } else if (!v.filesystem) return false;
    }
    return attached();
}

// A syscall error does not tell us whether the namespace changed. Remember
// both expected layouts until a stable observation proves which one exists.
int ImageViewerWindow::Recovery::commit(int source, int destination) {
    from = source;
    to = destination;
    const auto src = root + "/" + name(from);
    const auto dst = to == none ? std::string{} : root + "/" + name(to);
    int reason = 0;
    for (int attempt = 0; attempt < 6; ++attempt) {
        const auto epoch = szpont_tree_epoch();
        Artifact actual[none]{};
        file_version_t folder{};
        if (!epoch || !observe(actual) || szpont_lversion(root.c_str(), &folder) || !same(folder, parent)) return EAGAIN;
        if (epoch != szpont_tree_epoch()) continue;
        bool before = true, after = true;
        for (int i = 0; i < none; ++i) {
            before &= exact(actual[i].version, files[i].version);
            after &= exact(actual[i].version, i == from ? file_version_t{} :
                                             i == to ? files[from].version : files[i].version);
        }
        if (after) {
            if (to != none) files[to] = files[from];
            if (newest == from) newest = to;
            files[from] = {};
            from = to = none;
            dirty = true;
            return 0;
        }
        if (!before || !files[from].generation || (to != none && files[to].version.filesystem)) return EAGAIN;
        if (reason && reason != EAGAIN) return reason;
        reason = szpont_publish_sibling(src.c_str(), to == none ? nullptr : dst.c_str(),
                                        &files[from].version, nullptr, &folder, epoch) ? errno : EIO;
    }
    return reason ? reason : EAGAIN;
}

int ImageViewerWindow::Recovery::settle() {
    if (from != none) {
        if (int error = commit(from, to)) return error;
    }
    if (!dirty) return 0;
    if (sync_file && newest != none) {
        Handle f{openat(directory, name(newest).c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
        file_version_t v{};
        if (!private_file(f.fd) || fversion(f.fd, &v) || !exact(v, files[newest].version)) return EAGAIN;
        if (fsync(f.fd)) return errno;
        sync_file = false;
    }
    if (fsync(directory)) return errno;
    const auto epoch = szpont_tree_epoch();
    Artifact actual[none]{};
    if (!epoch || !observe(actual) || epoch != szpont_tree_epoch()) return EAGAIN;
    for (int i = 0; i < none; ++i)
        if (!exact(actual[i].version, files[i].version)) return EAGAIN;
    dirty = false;
    return 0;
}

int ImageViewerWindow::Recovery::remove() {
    if (int error = settle()) return error;
    // Retire older generations first, so an interruption never resurrects
    // an older edit in place of a more recent, still complete one.
    for (int i = 0; i < none; ++i) {
        if (i == newest || !files[i].generation) continue;
        if (int error = commit(i)) return error;
        if (int error = settle()) return error;
    }
    if (newest != none) {
        if (int error = commit(newest)) return error;
    }
    return settle();
}

// SVD1 wraps a session with a generation and a bitmap of outstanding edits.
// Histories inherited from a saved list are part of the view, not dirty rows.
namespace {
constexpr size_t bitmap_offset = 4 + sizeof(uint64_t);
constexpr size_t draft_header = bitmap_offset + max_files / 8;
}

void ImageViewerWindow::checkpoint_collection(bool retire) try {
    if (!current_ || !current_->collection) return;
    if (!draft_.record && (retire || draft_.pending.empty())) {
        if (retire) draft_ = {};
        return;
    }
    auto task = std::make_unique<Checkpoint>();
    if (!draft_.record) draft_.record = std::make_shared<Recovery>();
    task->record = draft_.record;
    task->collection = true;
    if (!retire && !draft_.pending.empty()) {
        task->selection = current_->collection;
        task->source.draft = draft_;
        task->source.active = current_->position;
        task->source.view = painted_;
    } else if (draft_.deferred) {
        // Saving or discarding this canvas cannot consume skipped edits.
        auto remaining = std::make_shared<Files>();
        for (const auto &row : *draft_.deferred) {
            task->source.draft.pending.insert(remaining->size());
            remaining->push_back(row.second);
        }
        task->selection = remaining;
        task->source.draft.record = draft_.record;
    }
    enqueue(std::move(task));
    if (retire) draft_ = {};
    else if (draft_.pending.empty()) {
        draft_.record.reset();
        draft_.deferred.reset();
    }
} catch (const std::bad_alloc &) { fail(tr("collection recovery"), tr("Not enough memory for snapshot")); }

int ImageViewerWindow::Checkpoint::encode_collection(std::string &bytes) {
    const auto &draft = source.draft;
    const size_t count = selection->size() + (draft.deferred ? draft.deferred->size() : 0);
    if (!count || count > max_files) return EFBIG;
    Session merged;
    merged.view = source.view;
    merged.lease = source.lease;
    merged.draft.record = record;
    merged.files.reserve(count);
    bytes.assign("SVD1", 4);
    bytes.append(reinterpret_cast<const char *>(&generation), sizeof generation);
    bytes.resize(draft_header);
    size_t live = 0;
    for (size_t i = 0; i < count; ++i) {
        const bool deferred = draft.deferred && draft.deferred->count(i);
        const bool pending = deferred || draft.pending.count(live);
        if (deferred) merged.files.push_back(draft.deferred->at(i));
        else {
            if (live >= selection->size()) return EINVAL;
            if (live == source.active) merged.active = i;
            merged.files.push_back((*selection)[live]);
            if (!pending && draft.exported.count(live)) merged.files.back().edit.reset();
            ++live;
        }
        if (pending) {
            if (!merged.files.back().edit) return EINVAL;
            bytes[bitmap_offset + i / 8] |= 1u << (i % 8);
        }
    }
    std::string payload;
    if (!merged.encode(payload)) return EINVAL;
    bytes += payload;
    const auto crc = checksum(bytes, bytes.size());
    bytes.append(reinterpret_cast<const char *>(&crc), sizeof crc);
    return 0;
}

int ImageViewerWindow::Recovery::scan_collection(Session &session) {
    if (!lease || !attached()) return EAGAIN;
    bool ambiguous = false;
    for (int i = 0; i < none; ++i) {
        auto &artifact = files[i];
        if (!artifact.version.filesystem) continue;
        Handle file{openat(directory, name(i).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
        struct stat st{};
        file_version_t version{};
        if (!private_file(file.fd) || fstat(file.fd, &st) || st.st_size <= off_t(draft_header + 4) ||
            st.st_size > off_t(draft_header + max_draft + 4)) continue;
        std::string bytes(st.st_size, 0);
        if (transfer(file.fd, bytes.data(), bytes.size()) || fversion(file.fd, &version) ||
            !exact(version, artifact.version) || bytes.compare(0, 4, "SVD1")) continue;
        uint32_t crc;
        uint64_t generation;
        memcpy(&crc, bytes.data() + bytes.size() - 4, 4);
        memcpy(&generation, bytes.data() + 4, sizeof generation);
        if (!generation || generation == UINT64_MAX || crc != checksum(bytes, bytes.size() - 4)) continue;
        Session candidate;
        if (!candidate.decode(bytes.substr(draft_header, bytes.size() - draft_header - 4), true) ||
            candidate.lease != lease || candidate.damaged_edits) continue;
        bool valid = true;
        for (size_t j = 0; j < max_files; ++j) {
            if (!(bytes[bitmap_offset + j / 8] & (1u << (j % 8)))) continue;
            if (j >= candidate.files.size() || !candidate.files[j].edit) { valid = false; break; }
            candidate.draft.pending.insert(j);
        }
        if (!valid || candidate.draft.pending.empty()) continue;
        artifact.generation = generation;
        if (newest != none && generation == files[newest].generation) ambiguous = true;
        if (newest == none || generation > files[newest].generation) {
            newest = i;
            ambiguous = false;
            session = std::move(candidate);
        }
    }
    if (newest == none || ambiguous) return EINVAL;
    dirty = sync_file = true;
    return settle();
}

int ImageViewerWindow::Checkpoint::encode_image(std::string &metadata, size_t &bytes) {
    const auto &image = document->original;
    if (!image.oriented_size().valid()) return EFBIG;
    if (!source.encode(metadata) || metadata.size() > 8192) return EINVAL;
    Header h{};
    h.magic = record->lease ? leased_magic : recovery_magic; h.uid = getuid(); h.length = metadata.size();
    h.width = image.width; h.height = image.height;
    h.low = generation; h.high = generation >> 32;
    auto frame = [&](const Frame &f, DiskEdit &edit) {
        if (!f.valid(image.oriented_size())) return false;
        auto t = f.transform;
        auto c = f.crop.value_or(PngRegion{});
        auto s = f.resize;
        edit = {{uint32_t(t.transpose | t.flip_x << 1 | t.flip_y << 2 | bool(f.crop) << 3),
                 uint32_t(c.x), uint32_t(c.y), uint32_t(c.size.width), uint32_t(c.size.height)},
                {uint32_t(s.size.width), uint32_t(s.size.height), s.nearest},
                s.source.left, s.source.top, s.source.right, s.source.bottom};
        return true;
    };
    if (!(saved_frame == Frame{}) && !frame(saved_frame, h.baseline)) return EINVAL;
    h.cursor = view.history.cursor; h.last = view.history.last;
    for (unsigned i = 0; i <= h.last; ++i)
        if (!frame(view.history.states[i], h.frames[i])) return EINVAL;
    bytes = h.width * h.height * 4;
    h.pixels_crc = crc32(0, image.rgba.get(), bytes);
    metadata.insert(0, reinterpret_cast<const char *>(&h), sizeof h);
    const auto crc = checksum(metadata, metadata.size());
    metadata.append(reinterpret_cast<const char *>(&crc), sizeof crc);
    return 0;
}

int ImageViewerWindow::Checkpoint::run() {
    if (work) return work();
    if (!document && !selection) return record->remove();
    if (record->lock < 0) {
        for (unsigned slot = 0; slot < slots; ++slot) {
            Recovery candidate;
            if (!candidate.acquire(slot, true, collection)) continue;
            std::swap(candidate.directory, record->directory);
            std::swap(candidate.lock, record->lock);
            record->root.swap(candidate.root);
            record->leaf.swap(candidate.leaf);
            record->parent = candidate.parent;
            record->guard = candidate.guard;
            record->lease = candidate.lease;
            break;
        }
        if (record->lock < 0) return ENOSPC;
    }
    auto &r = *record;
    if (int error = r.settle()) return error;
    if (collection && !generation) generation = r.newest == Recovery::none ? 1 : r.files[r.newest].generation + 1;
    if (!generation || generation == UINT64_MAX) return EOVERFLOW;
    if (r.newest != Recovery::none && generation <= r.files[r.newest].generation) return 0;
    source.lease = r.lease;
    std::string metadata;
    size_t pixel_length = 0;
    if (int error = collection ? encode_collection(metadata) : encode_image(metadata, pixel_length)) return error;
    return r.store(metadata, generation, pixel_length ? document->original.rgba.get() : nullptr, pixel_length);
}

int ImageViewerWindow::Recovery::store(const std::string &metadata, uint64_t generation,
                                       const unsigned char *pixels, size_t pixel_length) {
    auto &r = *this;

    // The previous winner has passed both barriers. Only older verified
    // generations can now be reclaimed. Never overwrite an occupied name.
    int stage = Recovery::none, target = Recovery::none;
    for (int i = 0; i < Recovery::none; ++i) {
        if (i == r.newest) continue;
        if (r.files[i].generation) {
            if (int error = r.commit(i)) return error;
            if (int error = r.settle()) return error;
        }
        if (!r.files[i].version.filesystem) {
            if (target == Recovery::none) target = stage;
            stage = i;
        }
    }
    if (stage == Recovery::none) return ENOSPC;
    if (!r.attached()) return EAGAIN;
    int fd = openat(r.directory, r.name(stage).c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    int error = transfer(fd, metadata.c_str(), metadata.size());
    if (!error && pixel_length) error = transfer(fd, pixels, pixel_length);
    const bool complete = !error;
    if (complete && fsync(fd)) error = errno;
    auto &staged = r.files[stage];
    bool known = private_file(fd) && !fversion(fd, &staged.version) && staged.version.filesystem;
    if (::close(fd) && !error) error = errno;
    if (!known || !complete) {
        // A short write can itself fill the volume. Release only our own
        // pinned stage; the previous winner is still the recovery baseline.
        if (known && !pixel_length) {
            staged.generation = generation;
            if (!r.commit(stage)) r.settle();
        }
        return error ? error : EIO;
    }
    staged.generation = generation;
    r.newest = stage;
    r.dirty = true;
    r.sync_file = !!error;
    if (error) return error;
    if (target != Recovery::none) {
        // Anchor the complete staging name before moving it, including for
        // the very first checkpoint where there is no previous generation.
        if (int result = r.settle()) return result;
        if (int result = r.commit(stage, target)) return result;
    }
    return r.settle();
}

int ImageViewerWindow::Recovery::scan(std::string &label) {
    int best = none;
    bool ambiguous = false, damaged = false;
    for (int i = 0; i < none; ++i) {
        if (!files[i].version.filesystem) continue;
        newest = i;
        Document summary;
        if (!read(summary, false)) { damaged = true; continue; }
        // SVR1/2 predate lease nonces. Never rank or retire a different
        // original alongside the published image on generation alone.
        if (!lease && best != none && (files[i].width != files[best].width ||
            files[i].height != files[best].height || files[i].pixels_crc != files[best].pixels_crc)) {
            damaged = true;
            continue;
        }
        files[i].generation = summary.restored_generation;
        if (best != none && files[i].generation == files[best].generation) ambiguous = true;
        if (best == none || files[i].generation > files[best].generation) {
            ambiguous = false;
            best = i;
            label = summary.path.empty() ? tr("Clipboard") : summary.path;
        }
    }
    newest = best;
    if (ambiguous || best == none) return EINVAL;
    label += tr(" · revision ") + std::to_string(files[best].generation);
    if (damaged) label += tr("\nUnverified files will be kept.");
    dirty = sync_file = true;
    return 0;
}

bool ImageViewerWindow::Recovery::read(Document &doc, bool pixels) {
    if (newest == none || !attached()) return false;
    const auto &base = files[newest].version;
    struct stat st{};
    if (lstat((root + "/" + name(newest)).c_str(), &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
        st.st_nlink != 1 || (st.st_mode & 0077)) return false;
    Handle file{openat(directory, name(newest).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    file_version_t now{};
    auto unchanged = [&] {
        return !fversion(file.fd, &now) && same(now, base) && now.changes == base.changes;
    };
    uint32_t magic;
    if (!private_file(file.fd) || !unchanged() || fstat(file.fd, &st) ||
        transfer(file.fd, reinterpret_cast<char *>(&magic), sizeof magic) ||
        (lease ? magic != leased_magic : (magic != legacy_magic && magic != recovery_magic))) return false;
    const bool legacy = magic == legacy_magic;
    const size_t header_size = legacy ? sizeof(LegacyHeader) : sizeof(Header);
    std::string data(header_size, '\0');
    memcpy(data.data(), &magic, sizeof magic);
    Header h{};
    // Both formats start with the same nine scalars. Verify the original
    // bytes before interpreting the version-specific geometry.
    if (transfer(file.fd, data.data() + sizeof magic, header_size - sizeof magic)) return false;
    memcpy(&h, data.data(), 9 * sizeof(uint32_t));
    if (h.uid != getuid() || h.length > 8192 || h.cursor > h.last || h.last >= 129 ||
        !PngSize{int(h.width), int(h.height)}.valid()) return false;
    const size_t bytes = h.width * h.height * 4;
    if (st.st_size != off_t(header_size + h.length + sizeof(uint32_t) + bytes)) return false;
    data.resize(header_size + h.length);
    uint32_t crc;
    Session source;
    if (transfer(file.fd, data.data() + header_size, h.length) ||
        transfer(file.fd, reinterpret_cast<char *>(&crc), sizeof crc) || checksum(data, data.size()) != crc ||
        !source.decode(data.substr(header_size)) || source.files.size() > 1 || (lease && source.lease != lease)) return false;
    const PngSize original{int(h.width), int(h.height)};
    if (legacy) {
        LegacyHeader old;
        memcpy(&old, data.data(), sizeof old);
        h.pixels_crc = old.pixels_crc;
        auto upgrade = [&](DiskFrame d, DiskSize grid) {
            const auto full = SourceWindow::full(original);
            return DiskEdit{d, grid, 0, 0, full.right, full.bottom};
        };
        if (old.saved.width || old.saved.height || old.saved.nearest || old.baseline.flags ||
            old.baseline.x || old.baseline.y || old.baseline.width || old.baseline.height)
            h.baseline = upgrade(old.baseline, old.saved);
        for (unsigned i = 0; i <= h.last; ++i) h.frames[i] = upgrade(old.frames[i], old.applied);
    } else memcpy(&h, data.data(), sizeof h);
    auto frame = [&](const DiskEdit &edit, Frame &f) {
        const auto d = edit.frame;
        if (d.flags > 15 || edit.grid.nearest > 1) return false;
        const PngSize grid{int(edit.grid.width), int(edit.grid.height)};
        f.resize = {grid, bool(edit.grid.nearest), {edit.left, edit.top, edit.right, edit.bottom}};
        f.transform = {bool(d.flags & 1), bool(d.flags & 2), bool(d.flags & 4)};
        if (d.flags & 8) {
            PngRegion crop{int(d.x), int(d.y), {int(d.width), int(d.height)}};
            if (legacy) {
                const auto display = grid.oriented(f.transform);
                if (!crop.fits(display)) return false;
                crop = crop.oriented(display, f.transform.inverse());
            }
            f.crop = crop;
        } else if (d.x || d.y || d.width || d.height) return false;
        return f.valid(original);
    };
    auto view = std::make_shared<View>();
    static_cast<Presentation &>(*view) = source.view;
    view->history.cursor = h.cursor; view->history.last = h.last;
    const DiskEdit empty{}; // Clipboard images have no saved baseline.
    Frame saved{};
    if (memcmp(&h.baseline, &empty, sizeof empty) && !frame(h.baseline, saved)) return false;
    for (unsigned i = 0; i <= h.last; ++i)
        if (!frame(h.frames[i], view->history.states[i])) return false;
    doc.restored_generation = (uint64_t(h.high) << 32) | h.low;
    if (!doc.restored_generation || doc.restored_generation == UINT64_MAX) return false;
    if (!source.files.empty()) {
        doc.recovered_source = source.files.front();
        doc.path = doc.recovered_source->path;
    }
    if (pixels && doc.restored_generation != files[newest].generation) return false;
    auto rgba = std::make_unique<unsigned char[]>(pixels ? bytes : 65536);
    uint32_t digest = 0;
    for (size_t pos = 0; pos < bytes;) {
        auto chunk = std::min<size_t>(bytes - pos, 65536);
        auto out = rgba.get() + (pixels ? pos : 0);
        if (transfer(file.fd, out, chunk)) return false;
        digest = crc32(digest, out, chunk);
        pos += chunk;
    }
    if (digest != h.pixels_crc || !unchanged() || !attached() ||
        szpont_lversion((root + "/" + name(newest)).c_str(), &now) || !exact(now, base)) return false;
    if (!pixels) {
        files[newest].width = h.width;
        files[newest].height = h.height;
        files[newest].pixels_crc = h.pixels_crc;
        return true;
    }
    doc.original = {int(h.width), int(h.height), std::move(rgba)};
    doc.saved_frame = saved;
    doc.restored = std::move(view);
    doc.report = tr("Recovered clipboard image");
    if (doc.recovered_source) {
        Snapshot named;
        const auto &entry = *doc.recovered_source;
        doc.report = named.lookup(entry.path) && entry.accepts(named) ? tr("Recovered copy: ") :
                     tr("Source or folder changed; recovered independent copy: ");
        doc.report += entry.path;
    }
    return true;
}

// SVP1 always contains the original save, never authority to replace a slot.
// A second generation can additionally identify an attempted publication.
int ImageViewerWindow::ProfileTask::persist(bool publishing) {
    if (!recovery) {
        for (unsigned slot = 0; slot < slots; ++slot) {
            auto record = std::make_shared<Recovery>();
            if (!record->acquire(slot, true, false, true)) continue;
            recovery = std::move(record);
            break;
        }
        if (!recovery) return ENOSPC;
    }
    auto &r = *recovery;
    if (int error = r.settle()) return error;
    uint64_t next = r.newest == Recovery::none ? 1 : r.files[r.newest].generation + 1;
    if (!next || next == UINT64_MAX) return EOVERFLOW;
    const auto &local = original ? *original : *this;
    const auto &source = *local.session;
    Session snapshot;
    snapshot.active = source.active;
    snapshot.view = source.view;
    snapshot.lease = r.lease;
    snapshot.draft.record = recovery; // Keep full edit histories like a collection draft.
    std::string payload;
    const auto &files = local.selection ? *local.selection : source.files;
    if (files.empty() || !snapshot.encode(payload, &files)) return EINVAL;
    std::string bytes("SVP1");
    auto put = [&](const auto &v) { bytes.append(reinterpret_cast<const char *>(&v), sizeof v); };
    auto token = [&](const file_version_t &v) { put(v.filesystem); put(v.inode); put(v.generation); put(v.changes); };
    bool legacy = local.operation == Library::Legacy;
    put(next);
    put(int32_t(legacy ? -1 : local.operation == Library::Create ? temporary_selection : source.named.slot));
    token(legacy && local.base ? local.base->token : source.named.version);
    put(uint8_t(local.repair));
    put(int32_t(!publishing || operation == Library::Legacy ? -1 : session->named.slot));
    token(publishing ? candidate->token : file_version_t{});
    put(publishing ? checksum(candidate->bytes, candidate->bytes.size()) : uint32_t{});
    put(uint8_t(legacy ? 0 : source.named.name.size()));
    if (!legacy) bytes += source.named.name;
    size_t bitmap = bytes.size();
    bytes.resize(bitmap + max_files / 8);
    for (auto index : source.skipped)
        if (index < files.size()) bytes[bitmap + index / 8] |= 1u << (index % 8);
    bytes += payload;
    put(checksum(bytes, bytes.size()));
    return r.store(bytes, next);
}

int ImageViewerWindow::ProfileTask::restore(const std::shared_ptr<Recovery> &record) {
    auto &r = *record;
    if (!r.lease || !r.attached()) return EINVAL;
    int32_t destination = -1;
    file_version_t prepared{};
    uint32_t expected{};
    bool ambiguous = false;
    for (int i = 0; i < Recovery::none; ++i) {
        auto &artifact = r.files[i];
        if (!artifact.version.filesystem) continue;
        Handle file{openat(r.directory, r.name(i).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
        struct stat st{};
        file_version_t actual{};
        if (!private_file(file.fd) || fstat(file.fd, &st) || st.st_size < 8 || st.st_size > off_t(max_draft + 1024)) continue;
        std::string bytes(st.st_size, 0);
        if (transfer(file.fd, bytes.data(), bytes.size()) || fversion(file.fd, &actual) ||
            !exact(actual, artifact.version) || bytes.compare(0, 4, "SVP1")) continue;
        size_t pos = 4, end = bytes.size() - 4;
        uint32_t crc;
        memcpy(&crc, bytes.data() + end, 4);
        if (crc != checksum(bytes, end)) continue;
        auto get = [&](auto &v) {
            if (sizeof v > end - pos) return false;
            memcpy(&v, bytes.data() + pos, sizeof v);
            pos += sizeof v;
            return true;
        };
        auto token = [&](file_version_t &v) {
            return get(v.filesystem) && get(v.inode) && get(v.generation) && get(v.changes);
        };
        uint64_t sequence;
        int32_t slot, target;
        uint8_t repairing, length;
        file_version_t version{}, installed{};
        uint32_t digest;
        if (!get(sequence) || !sequence || sequence == UINT64_MAX || !get(slot) || slot < temporary_selection ||
            slot >= library_slots || !token(version) || !get(repairing) || repairing > 1 || !get(target) ||
            target < -1 || target >= library_slots || !token(installed) || !get(digest) || !get(length) ||
            length > name_limit || length + max_files / 8 > end - pos) continue;
        auto label = bytes.substr(pos, length);
        if (slot == -1 ? !label.empty() : !valid_name(label)) continue;
        pos += length;
        auto bitmap = pos;
        pos += max_files / 8;
        Session decoded;
        if (!decoded.decode(bytes.substr(pos, end - pos), true) || decoded.damaged_edits ||
            decoded.files.empty() || decoded.lease != r.lease) continue;
        for (size_t j = 0; j < decoded.files.size(); ++j)
            if (bytes[bitmap + j / 8] & (1u << (j % 8))) decoded.skipped.insert(j);
        artifact.generation = sequence;
        if (r.newest != Recovery::none && sequence == r.files[r.newest].generation) ambiguous = true;
        if (r.newest != Recovery::none && sequence <= r.files[r.newest].generation) continue;
        r.newest = i;
        ambiguous = false;
        operation = slot == -1 ? Library::Legacy : slot == temporary_selection ? Library::Create : Library::Update;
        if (slot == -1) base = std::make_shared<ProfileVersion>(ProfileVersion{{}, version});
        decoded.named = {std::max(-1, slot), label, version};
        decoded.lease = 0;
        *session = std::move(decoded);
        repair = repairing;
        prepared = installed;
        destination = target;
        expected = digest;
    }
    if (r.newest == Recovery::none || ambiguous) return EINVAL;
    r.dirty = r.sync_file = true;
    if (int error = r.settle()) return error;
    if (prepared.filesystem) {
        // Settle the shared intent first. Never replay a copy or a replace
        // from this record, even when the destination has changed again.
        CollectionJournal journal;
        if (int error = journal.recover(true)) return error;
        ProfileIO::ProfileFile file(destination < 0 ? profile_name() : slot_name(destination));
        auto state = file.open_locked(false);
        bool published = false;
        if (state == ProfileRead::Loaded) state = file.snapshot([&](int fd, const std::string &path) {
            file_version_t now{};
            if (fversion(fd, &now)) return false;
            if (!exact(now, prepared)) return true;
            std::string bytes;
            published = load_bytes(fd, bytes, destination >= 0) && !bytes.empty() &&
                        checksum(bytes, bytes.size()) == expected && sync_parent_directory(path);
            return published;
        });
        if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return EIO;
        if (published) return r.remove();
    }
    recovery = record;
    conflict = restored = true;
    action = Action::Save;
    return 0;
}

int ImageViewerWindow::RecoverySearch::run() {
    if (!slot) for (unsigned index = 0; index < slots; ++index) {
        auto lease = std::make_shared<Recovery>();
        if (!lease->acquire(index, false, false, true)) continue;
        auto task = std::make_shared<ProfileTask>();
        int error = task->restore(lease);
        if (error == EINVAL) { unverified = true; continue; }
        if (error) return error;
        if (!task->conflict) continue;
        conflict = std::move(task);
        record = std::move(lease);
        return 0;
    }
    for (; slot < 2 * slots; ++slot) {
        auto candidate = std::make_shared<Recovery>();
        if (candidate->acquire(slot % slots, false, slot < slots)) {
            if (slot < slots) collection = std::make_shared<Session>();
            record = std::move(candidate); // Hold the lease through the GUI handoff.
            break;
        }
        if (candidate->directory < 0 && errno == ENOENT) break;
    }
    return 0;
}

void ImageViewerWindow::start_session(RecoveryWindow separate) {
    if (!worker_available()) { fail(tr("collection"), tr("Image worker unavailable")); return; }
    // Resolve collection intents even when image recovery takes precedence
    // or an explicit launch never requests automatic Resume.
    read_profile(false, true);
    review_recovery(true, 0, std::move(separate));
}

void ImageViewerWindow::review_recovery(bool startup, unsigned first, RecoveryWindow separate) try {
    if (!worker_available() || closing_ || profile_busy_ || (!separate && refresh_blocked())) return;
    auto search = std::make_shared<RecoverySearch>();
    search->slot = first;
    dispatch([search] { return search->run(); },
        [this, search, startup, separate = std::move(separate), ticket = worker_ticket(),
         revision = worker_revision()](int error) {
            profile_busy_ = false;
            update();
            if (closing_) return;
            if (error) { fail(tr("recovery"), tr("Cannot verify or sync recovery storage; retry Resume")); return; }
            if (search->unverified) profile_error_ = tr("Unverified conflict records kept for later");
            if (separate) {
                if (!search->record) return;
                auto viewer = separate();
                viewer->recovery_only_ = true;
                viewer->inspect_recovery(search, startup);
                return;
            }
            if (!session_current(ticket) || revision != worker_revision() || refresh_blocked()) {
                if (startup && !profile_base_) read_profile(false);
                return;
            }
            if (search->record) inspect_recovery(search, startup);
            else if (startup && recovery_only_) close();
            else resume_collection(startup);
        });
    profile_busy_ = true;
    update();
} catch (const std::bad_alloc &) { fail(tr("recovery"), tr("Not enough memory to check recovery storage")); }

void ImageViewerWindow::inspect_recovery(const std::shared_ptr<RecoverySearch> &search, bool startup) {
    if (!worker_available()) { fail(tr("recovery"), tr("Image worker unavailable")); return; }
    if (search->conflict) {
        if (pending_profile_) return;
        if (startup && !profile_base_) read_profile(false);
        pending_profile_ = search->conflict;
        pending_profile_->ticket = worker_ticket();
        pending_profile_->revision = worker_revision();
        profile_error_ = tr("Recovered collection conflict · Resume to review");
        return review_profile(false);
    }
    auto label = std::make_shared<std::string>();
    dispatch([search, label] {
        if (search->collection) return search->record->scan_collection(*search->collection);
        return search->record->scan(*label);
    },
        [this, search, label, startup, ticket = worker_ticket(), revision = worker_revision()](int error) {
            profile_busy_ = false;
            update();
            if (closing_) return;
            if (startup && !profile_base_) read_profile(false);
            if (!session_current(ticket) || revision != worker_revision() || refresh_blocked()) return;
            auto next = [this, startup, slot = search->slot] { review_recovery(startup, slot + 1); };
            if (error) {
                confirm_->present(tr("Unverified recovery files"), tr("No unique complete snapshot. Files kept for later."),
                                  tr("Continue"), next);
                return;
            }
            if (auto session = search->collection) {
                session->draft.record = search->record;
                const auto &path = session->files[session->active].path;
                auto summary = std::to_string(session->draft.pending.size()) + tr(" edited of ") +
                               std::to_string(session->files.size()) + tr(" images\n") + path;
                confirm_->present(tr("Unsaved collection"), summary, tr("Review"), [this, session] {
                    start_open(session->files[session->active].path, {}, 0, OpenMode::Inspect,
                               0, 0, {}, nullptr, false, session);
                }, tr("More…"), [this, session, next, summary] {
                    confirm_->present(tr("Keep for later or discard all edits?"), summary, tr("Skip"), next, tr("Discard"),
                        [this, session, next] {
                            dispatch([session] { return session->draft.record->remove(); }, [this, next](int result) {
                                if (result) fail(tr("recovery"), tr("Cannot remove snapshot; retry Resume"));
                                else next();
                            });
                        });
                });
                return;
            }
            confirm_->present(tr("Unsaved image · ") + std::to_string(search->slot % slots + 1),
                *label + tr("\nSkip keeps the snapshot for later."), tr("Recover"), [this, record = search->record] {
                    start_open(tr("Recovered image"), {}, 0, OpenMode::Recover, 0, 0, {}, nullptr, false, {}, record);
                }, tr("Skip"), next);
        });
    profile_busy_ = true;
    update();
}
} // namespace SzpontView
