#include "ImageViewerWindow.hpp"
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <cerrno>
#include <cstring>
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
        if (!current_ || current_->clipboard_owner) { fail("collection", "Open an image from disk first"); return; }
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

} // namespace SzpontView
