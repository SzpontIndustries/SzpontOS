#include "ImageViewerWindow.hpp"
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <zlib.h>

namespace SzpontView {
using namespace SzpontUI;
namespace {
constexpr size_t max_bytes = 512 * 1024, max_files = 4096, max_path = 4095;
constexpr uint32_t format = 0x31575653; // SVW1, little-endian LP64

std::string profile_name() {
    return "szpontview-" + std::to_string(getuid());
}

bool load_bytes(int fd, std::string &bytes) {
    struct stat st{};
    if (fstat(fd, &st) || st.st_uid != getuid() || st.st_size <= 0 || st.st_size > off_t(max_bytes))
        return false;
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

bool valid_view(float zoom, double x, double y) {
    return zoom >= 1.0f / 16384 && zoom <= 10 && x >= -1000000 && x <= 1000000 &&
           y >= -1000000 && y <= 1000000;
}
} // namespace

// Store individual scalars, never struct stat padding, pixel buffers or edit history.
bool ImageViewerWindow::Session::encode(std::string &data) const {
    if (files.size() > max_files || (!files.empty() && active >= files.size()) ||
        !valid_view(view.zoom, view.pan_x, view.pan_y)) return false;
    uint64_t nonce;
    if (getentropy(&nonce, sizeof nonce)) return false;
    auto put = [&](const auto &value) {
        data.append(reinterpret_cast<const char *>(&value), sizeof value);
    };
    auto token = [&](file_version_t v) { put(v.filesystem); put(v.inode); put(v.generation); put(v.changes); };
    put(format); put(nonce); put(uint32_t(files.size())); put(uint32_t(active));
    put(uint8_t(view.fit)); put(view.zoom); put(view.pan_x); put(view.pan_y);
    std::string cwd;
    for (const auto &entry : files) {
        auto path = entry.path;
        if (path.empty() || path.find('\0') != std::string::npos) return false;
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
        if (data.size() > max_bytes - sizeof(uint32_t)) return false;
    }
    put(checksum(data, data.size()));
    return true;
}

bool ImageViewerWindow::Session::decode(const std::string &data) {
    if (data.size() < sizeof(uint32_t) || data.size() > max_bytes) return false;
    size_t pos = 0, end = data.size() - sizeof(uint32_t);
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
    uint32_t magic, count, index;
    uint64_t nonce;
    uint8_t fit;
    if (!get(magic) || magic != format || !get(nonce) || !get(count) || count > max_files ||
        !get(index) || index >= std::max(count, 1u) || !get(fit) || fit > 1 || !get(view.zoom) ||
        !get(view.pan_x) || !get(view.pan_y) || !valid_view(view.zoom, view.pan_x, view.pan_y)) return false;
    active = index;
    view.fit = fit;
    files.resize(count);
    for (auto &entry : files) {
        uint32_t length;
        if (!get(length) || !length || length > max_path || length > end - pos || data[pos] != '/' ||
            memchr(data.data() + pos, 0, length)) return false;
        entry.path.assign(data, pos, length);
        pos += length;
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
    return pos == end;
}

bool ImageViewerWindow::read_profile() {
    ProfileRead state;
    profile_base_ = ProfileIO::read_profile<std::string>(profile_name(), {}, load_bytes, &state);
    profile_known_ = state == ProfileRead::Loaded || state == ProfileRead::Missing;
    return profile_known_;
}

void ImageViewerWindow::save_collection(bool clear) try {
    if (refresh_blocked()) return;
    if (!profile_known_) { fail("collection", "Cannot verify profile; retry Resume"); return; }
    Session session;
    if (!clear) {
        if (!current_ || current_->detached()) { fail("collection", "Open an image from disk first"); return; }
        session.view = painted_;
        if (current_->collection) {
            if (current_->collection->size() > max_files) { fail("collection", "Too many images"); return; }
            session.files = *current_->collection;
            session.active = current_->position;
        } else {
            file_version_t parent{};
            if (current_->single_choice) parent = current_->single_choice->front().parent;
            else {
                Snapshot folder;
                if (!folder.lookup(directory_, true)) { fail(directory_, "Cannot identify folder"); return; }
                parent = folder.token();
            }
            session.files.push_back({{current_file_, displayed_.token(), parent}, displayed_});
        }
    }
    // A fresh nonce even for an empty list makes a clear visible to stale windows.
    std::string bytes, error, actual;
    if (!session.encode(bytes)) { fail("collection", "List too large or missing document identity"); return; }
    auto result = ProfileIO::publish_profile(profile_name(), profile_base_, actual, load_bytes,
        [&](FILE *file) { return fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size(); },
        error, "Saved list changed in another window. Resume before saving.");
    if (result == ProfileSave::Saved || (result == ProfileSave::PublishedUnsynced && actual == bytes))
        profile_base_.swap(bytes);
    if (result == ProfileSave::Saved) {
        status_.clear();
        notice_ = clear ? "Saved collection cleared" : "Collection and view saved · image edits are not included";
    } else status_ = error;
    update();
} catch (const std::bad_alloc &) { fail("collection", "Not enough memory to save"); }

void ImageViewerWindow::resume_collection(bool startup) try {
    if (refresh_blocked()) return;
    if (!(startup ? profile_known_ : read_profile())) { fail("collection", "Cannot read saved list"); return; }
    auto session = std::make_shared<Session>();
    if (!profile_base_.empty() && !session->decode(profile_base_)) {
        fail("collection", "Invalid saved list; use Clear list");
        return;
    }
    if (session->files.empty()) {
        if (!startup) fail("collection", "No saved list");
        return;
    }
    start_open(session->files[session->active].path, {}, 0, OpenMode::Inspect, 0, 0, {}, nullptr, false, session);
} catch (const std::bad_alloc &) { fail("collection", "Not enough memory to resume"); }

void ImageViewerWindow::Session::skip(size_t index) {
    if (!skipped++) first_skipped = files[index].path;
    files[index].path.clear();
}

std::string ImageViewerWindow::Session::report() const {
    return skipped ? "Skipped " + std::to_string(skipped) + ": " + first_skipped : "";
}

// Runs on the decoder thread. No pixels (including thumbnails) are requested
// until the UI has accepted or removed each changed slot.
void ImageViewerWindow::Session::inspect(const std::atomic<uint64_t> &generation) {
    if (inspected) return; // A canvas resize can resubmit the same document.
    for (size_t i = 0; i < files.size(); ++i) {
        if (generation != ticket) return;
        auto &entry = files[i];
        Snapshot named, parent;
        auto slash = entry.path.rfind('/');
        struct stat st{};
        if (stat(entry.path.c_str(), &st) || !S_ISREG(st.st_mode) || !named.lookup(entry.path) ||
            !S_ISREG(named.info.st_mode) || !parent.lookup(entry.path.substr(0, slash ? slash : 1), true)) {
            skip(i);
            continue;
        }
        const bool replaced = !named.matches_token(entry.version) || !parent.matches_token(entry.parent);
        if (replaced || entry.version.changes != named.version.changes ||
            (entry.pinned.info.st_mode && !entry.pinned.matches(named))) changes.emplace_back(i, replaced);
        entry.version = named.token();
        entry.parent = parent.token();
        entry.pinned = named;
    }
    inspected = true;
}

void ImageViewerWindow::review_collection(const std::shared_ptr<Session> &session) try {
    if (!session_current(session->ticket)) return;
    if (session->cursor < session->changes.size()) {
        auto [index, replaced] = session->changes[session->cursor++];
        confirm_->present(replaced ? "Image or folder replaced" : "Saved image changed",
            session->files[index].path + "\nInclude this version in the collection?", "Include",
            [this, session] { review_collection(session); }, "Skip",
            [this, session, index] { session->skip(index); review_collection(session); });
        return;
    }
    auto files = std::make_shared<Files>();
    if (session->files[session->active].path.empty()) session->view = {};
    size_t position = 0;
    for (size_t i = 0; i < session->files.size(); ++i) {
        if (session->files[i].path.empty()) continue;
        if (i < session->active) ++position;
        files->push_back(std::move(session->files[i]));
    }
    if (files->empty()) { status_ = session->report(); update(); return; }
    if (position == files->size()) position = 0;
    start_open((*files)[position].path, files, position, OpenMode::Resume, files->size(), 0, {}, nullptr, true, session);
} catch (const std::bad_alloc &) { fail("collection", "Not enough memory to review"); }

namespace {
constexpr unsigned slots = 32;
constexpr uint32_t legacy_magic = 0x31525653; // SVR1
constexpr uint32_t recovery_magic = 0x32525653; // SVR2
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

ImageViewerWindow::Recovery::~Recovery() {
    if (lock >= 0) ::close(lock);
    if (directory >= 0) ::close(directory);
}

// The lease lives on a stable sibling, never on the inode replaced by rename.
bool ImageViewerWindow::Recovery::acquire(unsigned slot, bool create) {
    root = ProfileIO::profile_directory();
    if (root.empty()) return false;
    root += "/" + profile_name() + "-recovery";
    leaf = "image-" + std::to_string(slot);
    if (root.size() + leaf.size() + 8 >= 256 || (create && !ProfileIO::make_directory(root))) return false;
    directory = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st{};
    if (directory < 0 || fstat(directory, &st) || st.st_uid != getuid() || (st.st_mode & 0077) ||
        fversion(directory, &parent)) return false;
    lock = openat(directory, (leaf + ".lock").c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC |
                  (create ? O_CREAT : 0), 0600);
    if (!private_file(lock) || flock(lock, LOCK_EX | LOCK_NB)) return false;
    Handle file{openat(directory, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    if (create) return file.fd < 0 && errno == ENOENT;
    return private_file(file.fd) && !fversion(file.fd, &base);
}

int ImageViewerWindow::Recovery::commit(const std::string &from, const file_version_t &version, bool publish) {
    const auto path = root + "/" + leaf;
    for (int i = 0; i < 4; ++i) {
        auto epoch = szpont_tree_epoch();
        file_version_t now{};
        if (szpont_lversion(root.c_str(), &now) || !same(now, parent)) return EAGAIN;
        if (!szpont_publish_sibling(from.c_str(), publish ? path.c_str() : nullptr, &version,
                                    publish && base.filesystem ? &base : nullptr, &now, epoch)) return 0;
        int reason = errno;
        if (reason != EAGAIN || epoch == szpont_tree_epoch()) return reason;
    }
    return EAGAIN;
}

int ImageViewerWindow::Recovery::remove() {
    if (!base.filesystem) return 0;
    int error = commit(root + "/" + leaf, base, false);
    if (error) return error;
    base = {};
    return fsync(directory) ? errno : 0;
}

int ImageViewerWindow::Checkpoint::run() {
    if (!document) return record->remove();
    if (record->lock < 0) {
        for (unsigned slot = 0; slot < slots; ++slot) {
            Recovery candidate;
            if (!candidate.acquire(slot, true)) continue;
            std::swap(candidate.directory, record->directory);
            std::swap(candidate.lock, record->lock);
            record->root.swap(candidate.root);
            record->leaf.swap(candidate.leaf);
            record->parent = candidate.parent;
            break;
        }
        if (record->lock < 0) return ENOSPC;
    }
    auto &r = *record;
    const auto &image = document->original;
    if (!image.oriented_size().valid()) return EFBIG;
    std::string metadata;
    if (!source.encode(metadata) || metadata.size() > 8192) return EINVAL;
    Header h{};
    h.magic = recovery_magic; h.uid = getuid(); h.length = metadata.size();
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
    const size_t bytes = h.width * h.height * 4;
    h.pixels_crc = crc32(0, image.rgba.get(), bytes);
    metadata.insert(0, reinterpret_cast<const char *>(&h), sizeof h);
    const auto crc = checksum(metadata, metadata.size());
    metadata.append(reinterpret_cast<const char *>(&crc), sizeof crc);

    // A crash can leave one staging inode per slot. Reclaim it only under
    // the same lease and with its exact version, never by an unchecked unlink.
    const auto temp = r.leaf + ".tmp", path = r.root + "/" + temp;
    Handle old{openat(r.directory, temp.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    file_version_t staged{};
    if (old.fd >= 0) {
        if (!private_file(old.fd) || fversion(old.fd, &staged)) return EACCES;
        if (int error = r.commit(path, staged, false)) return error;
        ::close(old.fd); old.fd = -1;
    }
    int fd = openat(r.directory, temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    int error = transfer(fd, metadata.c_str(), metadata.size());
    if (!error) error = transfer(fd, static_cast<const unsigned char *>(image.rgba.get()), bytes);
    if (!error && fsync(fd)) error = errno;
    bool known = !fversion(fd, &staged);
    if (::close(fd) && !error) error = errno;
    if (!known) return error ? error : EIO;
    if (!error) error = r.commit(path, staged, true);
    if (error) { r.commit(path, staged, false); return error; }
    r.base = staged;
    return fsync(r.directory) ? errno : 0;
}
bool ImageViewerWindow::Recovery::read(Document &doc, bool pixels) {
    Handle file{openat(directory, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    struct stat st{};
    file_version_t now{};
    auto unchanged = [&] {
        return !fversion(file.fd, &now) && same(now, base) && now.changes == base.changes;
    };
    uint32_t magic;
    if (!private_file(file.fd) || !unchanged() || fstat(file.fd, &st) ||
        transfer(file.fd, reinterpret_cast<char *>(&magic), sizeof magic) ||
        (magic != legacy_magic && magic != recovery_magic)) return false;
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
        !source.decode(data.substr(header_size)) || source.files.size() > 1) return false;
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
    if (!pixels) return true;
    auto rgba = std::make_unique<unsigned char[]>(bytes);
    if (transfer(file.fd, rgba.get(), bytes) || crc32(0, rgba.get(), bytes) != h.pixels_crc || !unchanged()) return false;
    doc.original = {int(h.width), int(h.height), std::move(rgba)};
    doc.saved_frame = saved;
    doc.restored = std::move(view);
    doc.report = "Recovered clipboard image";
    if (doc.recovered_source) {
        Snapshot named;
        const auto &entry = *doc.recovered_source;
        doc.report = named.lookup(entry.path) && entry.accepts(named) ? "Recovered copy: " :
                     "Source or folder changed; recovered independent copy: ";
        doc.report += entry.path;
    }
    return true;
}

bool ImageViewerWindow::review_recovery(std::function<void()> fallback, unsigned first) try {
    if (refresh_blocked()) return false;
    for (unsigned slot = first; slot < slots; ++slot) {
        auto record = std::make_shared<Recovery>();
        if (!record->acquire(slot, false)) {
            if (record->directory < 0 && errno == ENOENT) break;
            continue;
        }
        Document summary;
        bool valid = record->read(summary, false);
        auto label = valid ? (summary.path.empty() ? "Clipboard" : summary.path) : "Invalid recovery record";
        auto next = [this, slot, fallback] {
            if (!review_recovery(fallback, slot + 1)) fallback();
        };
        confirm_->present("Unsaved image · " + std::to_string(slot + 1), label + "\nSkip keeps the snapshot for later.",
            valid ? "Recover" : "Delete", [this, record, valid, next] {
                if (!valid) {
                    confirm_->present("Delete damaged snapshot?", "This cannot be undone.", "Delete", [this, record, next] {
                        if (int error = record->remove()) fail("recovery", strerror(error));
                        else next();
                    });
                    return;
                }
                start_open("Recovered image", {}, 0, OpenMode::Recover, 0, 0, {}, nullptr, false, {}, record);
            }, "Skip", next);
        return true;
    }
    return false;
} catch (const std::bad_alloc &) { return fail("recovery", "Not enough memory to review"); }
} // namespace SzpontView
