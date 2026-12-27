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
bool exact(const file_version_t &a, const file_version_t &b);
} // namespace

// Store individual scalars, never struct stat padding, pixel buffers or edit history.
bool ImageViewerWindow::Session::encode(std::string &data, const Files *selection) const {
    const auto &files = selection ? *selection : this->files;
    if (files.size() > max_files || (!files.empty() && active >= files.size()) ||
        !valid_view(view.zoom, view.pan_x, view.pan_y)) return false;
    uint64_t nonce = lease;
    if (!nonce && getentropy(&nonce, sizeof nonce)) return false;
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
    lease = nonce;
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

bool ImageViewerWindow::ProfileVersion::operator==(const ProfileVersion &other) const {
    return exact(token, other.token) && bytes == other.bytes;
}

// Only the executor touches the profile. Keep the staged inode as well as the
// serialized nonce: even a byte-for-byte replacement is a different version.
int ImageViewerWindow::ProfileTask::run() {
    const bool writing = action == Action::Save || action == Action::Clear;
    if (writing && candidate->bytes.empty()) {
        std::string bytes;
        if (!session->encode(bytes, selection.get())) return EINVAL;
        candidate->bytes.swap(bytes);
    }
    ProfileIO::ProfileFile file(profile_name());
    auto state = file.open_locked(writing);
    ProfileVersion observed;
    bool synced = false;
    if (state == ProfileRead::Loaded) {
        state = file.snapshot([&](int fd, const std::string &path) {
            if (fversion(fd, &observed.token) || !observed.token.filesystem || !load_bytes(fd, observed.bytes))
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
    if (action == Action::Read) {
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
        if (action == Action::Sync || !(observed == *base)) return EEXIST;
        // Definitely not installed. Only an explicit retry may publish again.
        action = clear ? Action::Clear : Action::Save;
        message = "Saved list unchanged; original snapshot retained";
        return EIO;
    }
    if (!(observed == *base)) return EEXIST;
    auto &bytes = candidate->bytes;
    // If allocation fails after rename, retry through observation too.
    action = Action::Verify;
    auto result = file.publish([&](FILE *out) {
        return fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
    }, {}, message, [&](int fd, const std::string &) {
        std::string staged;
        return !fversion(fd, &candidate->token) && candidate->token.filesystem &&
               load_bytes(fd, staged) && staged == bytes;
    });
    if (result == ProfileSave::Saved) return 0;
    if (result == ProfileSave::Conflict) return EEXIST;
    if (result == ProfileSave::Failed) {
        action = clear ? Action::Clear : Action::Save;
        return EIO;
    }
    if (result == ProfileSave::PublishedUnsynced) action = Action::Sync;
    return EAGAIN;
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
    if (task->action == Action::Read) {
        // A manual open during the first read still needs a compare-and-swap
        // baseline, but a stale Resume must not advance an existing baseline.
        const bool apply = !closing_ && current && !refresh_blocked();
        if ((apply || !profile_base_) && (!error || error == EINVAL)) profile_base_ = task->candidate;
        if (!apply) return;
        if (error) {
            fail("collection", error == EINVAL ? "Invalid saved list; use Clear list" :
                 error == EEXIST ? "Saved list changed while reading; retry Resume" : "Cannot read saved list; retry Resume");
            return;
        }
        auto &session = task->session;
        if (session->files.empty()) {
            if (!task->startup) fail("collection", "No saved list");
            return;
        }
        start_open(session->files[session->active].path, {}, 0, OpenMode::Inspect, 0, 0, {}, nullptr, false, session);
        return;
    }
    if (error == EAGAIN) {
        try { submit_profile(task); return; }
        catch (const std::bad_alloc &) { error = ENOMEM; }
    }
    if (error) {
        pending_profile_ = task;
        if (error == EEXIST) {
            profile_base_.reset();
            profile_error_ = "Saved list changed in another window. Resume to reload.";
        } else if (task->action == Action::Sync) profile_error_ = "List published; Resume to retry folder sync";
        else if (task->action == Action::Verify) profile_error_ = "Publication uncertain; Resume to verify";
        else profile_error_ = (task->message.empty() ? std::string(strerror(error)) : task->message) + " · Resume to retry";
        return;
    }
    profile_base_ = task->candidate;
    if (current && !closing_) {
        status_.clear();
        notice_ = task->clear ? "Saved collection cleared" : "Collection and view saved · image edits are not included";
    }
}

void ImageViewerWindow::resolve_profile(bool closing) {
    using Action = ProfileTask::Action;
    const bool conflict = !profile_base_;
    const auto action = pending_profile_->action;
    const bool sync = action == Action::Sync, verify = action == Action::Verify;
    const char *title = conflict ? "Saved list conflict" : sync ? "List published; folder sync pending" :
                        verify ? "List publication uncertain" : "List not published";
    const char *retry = conflict ? "Reload" : sync ? "Sync folder" : verify ? "Verify" :
                        pending_profile_->clear ? "Retry clear" : "Retry save";
    std::string detail = profile_error_;
    if (!conflict && !sync && !verify && !pending_profile_->clear &&
        (!session_current(pending_profile_->ticket) || pending_profile_->revision != worker_revision()))
        detail += "\nRetry saves the previous list and view, not the current image.";
    confirm_->present(title, detail, retry,
        [this, closing, conflict] {
            if (conflict) {
                pending_profile_.reset();
                profile_error_.clear();
                resume_collection();
                return;
            }
            try { submit_profile(pending_profile_); }
            catch (const std::bad_alloc &) { fail("collection", "Not enough memory to retry"); return; }
            pending_profile_.reset();
            profile_error_.clear();
            closing_ = closing;
        }, closing ? "Close anyway" : "Dismiss failure", [this, closing] {
            pending_profile_.reset();
            profile_error_.clear();
            if (closing) close();
            else update();
        });
}

void ImageViewerWindow::read_profile(bool resume, bool startup) try {
    if (!worker_available() || closing_) return;
    auto task = std::make_shared<ProfileTask>();
    task->resume = resume;
    task->startup = startup;
    task->ticket = worker_ticket();
    task->revision = worker_revision();
    submit_profile(task);
} catch (const std::bad_alloc &) { fail("collection", "Not enough memory to read profile"); }

void ImageViewerWindow::save_collection(bool clear) try {
    if (closing_ || refresh_blocked() || profile_busy_ || !worker_available()) return;
    if (pending_profile_) { resolve_profile(false); return; }
    if (!profile_base_) { fail("collection", "Cannot verify profile; retry Resume"); return; }
    auto task = std::make_shared<ProfileTask>();
    task->action = clear ? ProfileTask::Action::Clear : ProfileTask::Action::Save;
    task->clear = clear;
    task->base = profile_base_;
    task->ticket = worker_ticket();
    task->revision = worker_revision();
    auto &session = *task->session;
    if (!clear) {
        if (!current_ || current_->detached()) { fail("collection", "Open an image from disk first"); return; }
        session.view = view_;
        if (current_->collection) {
            if (current_->collection->size() > max_files) { fail("collection", "Too many images"); return; }
            task->selection = current_->collection;
            session.active = current_->position;
        } else {
            auto parent = current_->single_choice ? current_->single_choice->front().parent : current_->source_parent;
            if (!parent.inode) { fail(directory_, "Cannot identify folder"); return; }
            session.files.push_back({{current_file_, displayed_.token(), parent}, displayed_});
        }
    }
    // A fresh nonce even for an empty list makes a clear visible to stale windows.
    submit_profile(task);
} catch (const std::bad_alloc &) { fail("collection", "Not enough memory to save"); }

void ImageViewerWindow::resume_collection(bool startup) {
    if (closing_ || refresh_blocked() || profile_busy_ || !worker_available()) return;
    if (pending_profile_) { resolve_profile(false); return; }
    read_profile(true, startup);
}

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
    auto files = std::make_shared<Files>(std::move(session->files));
    size_t position = session->active;
    if (session->skipped) {
        if ((*files)[position].path.empty()) session->view = {};
        auto skipped = [](const Entry &entry) { return entry.path.empty(); };
        position -= std::count_if(files->begin(), files->begin() + position, skipped);
        files->erase(std::remove_if(files->begin(), files->end(), skipped), files->end());
    }
    if (files->empty()) { status_ = session->report(); update(); return; }
    if (position == files->size()) position = 0;
    start_open((*files)[position].path, files, position, OpenMode::Resume, files->size(), 0, {}, nullptr, true, session);
} catch (const std::bad_alloc &) { fail("collection", "Not enough memory to review"); }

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

int ImageViewerWindow::Checkpoint::run() {
    if (work) return work();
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
            record->guard = candidate.guard;
            record->lease = candidate.lease;
            break;
        }
        if (record->lock < 0) return ENOSPC;
    }
    auto &r = *record;
    if (int error = r.settle()) return error;
    if (!generation || generation == UINT64_MAX) return EOVERFLOW;
    if (r.newest != Recovery::none && generation <= r.files[r.newest].generation) return 0;
    source.lease = r.lease;
    const auto &image = document->original;
    if (!image.oriented_size().valid()) return EFBIG;
    std::string metadata;
    if (!source.encode(metadata) || metadata.size() > 8192) return EINVAL;
    Header h{};
    h.magic = r.lease ? leased_magic : recovery_magic; h.uid = getuid(); h.length = metadata.size();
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
    if (!error) error = transfer(fd, static_cast<const unsigned char *>(image.rgba.get()), bytes);
    const bool complete = !error;
    if (complete && fsync(fd)) error = errno;
    auto &staged = r.files[stage];
    bool known = private_file(fd) && !fversion(fd, &staged.version) && staged.version.filesystem;
    if (::close(fd) && !error) error = errno;
    if (!known || !complete) return error ? error : EIO;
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
            label = summary.path.empty() ? "Clipboard" : summary.path;
        }
    }
    newest = best;
    if (ambiguous || best == none) return EINVAL;
    label += " · revision " + std::to_string(files[best].generation);
    if (damaged) label += "\nUnverified files will be kept.";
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

int ImageViewerWindow::RecoverySearch::run() {
    for (; slot < slots; ++slot) {
        auto candidate = std::make_shared<Recovery>();
        if (candidate->acquire(slot, false)) {
            record = std::move(candidate); // Hold the lease through the GUI handoff.
            break;
        }
        if (candidate->directory < 0 && errno == ENOENT) break;
    }
    return 0;
}

void ImageViewerWindow::start_session(RecoveryWindow separate) {
    if (!worker_available()) { fail("collection", "Image worker unavailable"); return; }
    if (separate) read_profile(false);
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
            if (error) { fail("recovery", "Cannot check recovery storage; retry Resume"); return; }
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
} catch (const std::bad_alloc &) { fail("recovery", "Not enough memory to check recovery storage"); }

void ImageViewerWindow::inspect_recovery(const std::shared_ptr<RecoverySearch> &search, bool startup) {
    if (!worker_available()) { fail("recovery", "Image worker unavailable"); return; }
    auto label = std::make_shared<std::string>();
    dispatch([search, label] { return search->record->scan(*label); },
        [this, search, label, startup, ticket = worker_ticket(), revision = worker_revision()](int error) {
            profile_busy_ = false;
            update();
            if (closing_) return;
            if (startup && !profile_base_) read_profile(false);
            if (!session_current(ticket) || revision != worker_revision() || refresh_blocked()) return;
            auto next = [this, startup, slot = search->slot] { review_recovery(startup, slot + 1); };
            if (error) {
                confirm_->present("Unverified recovery files", "No unique complete snapshot. Files kept for later.",
                                  "Continue", next);
                return;
            }
            confirm_->present("Unsaved image · " + std::to_string(search->slot + 1),
                *label + "\nSkip keeps the snapshot for later.", "Recover", [this, record = search->record] {
                    start_open("Recovered image", {}, 0, OpenMode::Recover, 0, 0, {}, nullptr, false, {}, record);
                }, "Skip", next);
        });
    profile_busy_ = true;
    update();
}
} // namespace SzpontView
