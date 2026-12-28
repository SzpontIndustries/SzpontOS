#include "ImageViewerWindow.hpp"
#include "CollectionInput.hpp"
#include "ProjectImageScan.hpp"
#include "DocumentHandoff.hpp"
#include "WallpaperHandoff.hpp"
#include "ViewerPreferencesJournal.hpp"
#include "ExportUndoJournal.hpp"
#include "ExportCapacity.hpp"
#include "SheetPages.hpp"
#include <SzpontUI/Widgets/FileSelection.hpp>
#include <cstdio>
#include <cerrno>
#include <sys/inotify.h>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <algorithm>
#include <cctype>
#include <atomic>
#include <tuple>
#include <utility>
#include <pthread.h>
#include <sys/eventfd.h>
#include <X11/keysym.h>
#include <zlib.h>

namespace {
constexpr const char *image_extensions[] = {".jpg", ".jpeg", ".png", ".bmp"};

// stbi can grow temporary buffers independently of the advertised pixel count
// (notably while inflating PNG). Account for all live decoder allocations.
// A full 16 MP RGBA PNG needs both pixel buffers, one filter byte per
// row and two scanlines of filter workspace while stb reconstructs it.
constexpr size_t decoder_limit = (128u << 20) + 9u * SzpontView::PngSize::max_side;
struct alignas(16) Allocation { size_t bytes; };
thread_local size_t decoder_bytes = 0;
thread_local size_t decoder_budget = decoder_limit;
// stb has no cancellation API. Refuse its next allocation on supersession
// so the codec unwinds through its own normal out-of-memory cleanup path.
thread_local const std::atomic<uint64_t> *decoder_generation = nullptr;
thread_local const std::atomic<bool> *decoder_cancelled = nullptr;
thread_local uint64_t decoder_ticket = 0;

void *decoder_resize(void *ptr, size_t bytes) {
    if ((decoder_generation && decoder_generation->load() != decoder_ticket) ||
        (decoder_cancelled && decoder_cancelled->load())) return nullptr;
    auto *block = ptr ? static_cast<Allocation *>(ptr) - 1 : nullptr;
    size_t retained = decoder_bytes - (block ? block->bytes : 0);
    if (retained > decoder_budget || bytes > decoder_budget - retained) return nullptr;
    block = static_cast<Allocation *>(realloc(block, sizeof(Allocation) + bytes));
    if (!block) return nullptr;
    block->bytes = bytes;
    decoder_bytes = retained + bytes;
    return block + 1;
}

void decoder_free(void *ptr) {
    if (!ptr) return;
    auto *block = static_cast<Allocation *>(ptr) - 1;
    decoder_bytes -= block->bytes;
    free(block);
}
}

#define STBI_MALLOC(n) decoder_resize(nullptr, (n))
#define STBI_REALLOC(p,n) decoder_resize((p), (n))
#define STBI_FREE(p) decoder_free(p)
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS 16384
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_SIMD
#include "stb_image.h"

namespace SzpontView {

using namespace SzpontUI;

struct File {
    int fd;
    explicit File(const std::string &path, int flags = 0, const PortableCollection *base = nullptr) {
        if (base) { fd = base->open_image(path); return; }
        do { fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | flags); }
        while (fd < 0 && errno == EINTR);
    }
    ~File() { if (fd >= 0) ::close(fd); }
    File(const File &) = delete;
    File &operator=(const File &) = delete;
};

bool ImageViewerWindow::Snapshot::capture(int fd) {
    if (fd < 0 || fstat(fd, &info)) return false;
    version = {};
    return !fversion(fd, &version) || errno == EOPNOTSUPP || errno == ENOSYS;
}

bool ImageViewerWindow::Snapshot::lookup(const std::string &path, bool directory) {
    File file(path, directory ? O_DIRECTORY : 0);
    return capture(file.fd);
}

bool ImageViewerWindow::Snapshot::same_object(const Snapshot &other) const {
    if (version.filesystem || other.version.filesystem)
        return version.filesystem == other.version.filesystem && version.inode == other.version.inode &&
               version.generation == other.version.generation;
    return info.st_dev == other.info.st_dev && info.st_ino == other.info.st_ino;
}

bool ImageViewerWindow::Snapshot::matches(const Snapshot &other) const {
    return same_object(other) && version.changes == other.version.changes &&
           info.st_size == other.info.st_size && info.st_mode == other.info.st_mode &&
           info.st_mtime == other.info.st_mtime && info.st_mtim.tv_nsec == other.info.st_mtim.tv_nsec &&
           info.st_ctime == other.info.st_ctime && info.st_ctim.tv_nsec == other.info.st_ctim.tv_nsec;
}

static bool has_choice(const FilePicker::OpenFile &file) {
    return file.parent.filesystem || file.parent.inode || file.parent.generation;
}

static std::string parent_path(const std::string &path) {
    auto slash = path.rfind('/');
    return slash == std::string::npos ? "." : path.substr(0, slash ? slash : 1);
}

static bool absolute(std::string &path) {
    if (path.empty()) return false;
    if (path.front() != '/') {
        char cwd[4096];
        if (!getcwd(cwd, sizeof cwd)) return false;
        path = std::string(cwd) + (strcmp(cwd, "/") ? "/" : "") + path;
    }
    return path.size() < 4096;
}

file_version_t ImageViewerWindow::Snapshot::token() const {
    return version.filesystem ? version : file_version_t{0, info.st_ino, info.st_dev, 0};
}

bool ImageViewerWindow::Entry::accepts(const Snapshot &named) const {
    return (!pinned.info.st_mode || pinned.matches(named)) && named.matches_choice(*this) &&
           (!base || base->matches(path, named.version));
}

ImageViewerWindow::Entry::State ImageViewerWindow::Entry::audit(Snapshot &named) const {
    if (!named.lookup(path)) return Missing;
    return S_ISREG(named.info.st_mode) && accepts(named) ? Valid : Changed;
}

bool ImageViewerWindow::Snapshot::matches_token(const file_version_t &token) const {
    if (!token.filesystem) return token.inode == info.st_ino && token.generation == info.st_dev;
    return token.filesystem == version.filesystem && token.inode == version.inode &&
           token.generation == version.generation;
}

bool ImageViewerWindow::Snapshot::matches_identity(const FilePicker::OpenFile &file) const {
    if (!has_choice(file)) return true; // CLI and XDND paths
    Snapshot parent;
    return matches_token(file.version) && parent.lookup(parent_path(file.path), true) && parent.matches_token(file.parent);
}

bool ImageViewerWindow::Snapshot::matches_choice(const FilePicker::OpenFile &file) const {
    return matches_identity(file) && (!has_choice(file) || version.changes == file.version.changes);
}

bool ImageViewerWindow::Document::matches_path() const {
    Snapshot named;
    return named.lookup(path) && expected.matches(named) &&
           (!collection || (*collection)[position].accepts(named)) &&
           (!single_choice || single_choice->front().accepts(named));
}

struct ImageViewerWindow::Export {
    std::optional<PngComparison> comparison;
    std::shared_ptr<const Document> reference;
    Files inputs;
    PngSize composite;
    bool transfer_comparison(BatchExportJournal::Codec &io);
    std::shared_ptr<const Files> sheet;
    PngSheet layout;
    bool recipe{}, rebuilding{};
    Message space_preview;
    bool single{}, recheck{}, space_blocked{}, destination_changed{};
    std::string suggested;
    Message picker_title;
    std::shared_ptr<const PreparedPng> prepared;
    size_t recipe_size{};
    enum class Allocation { Png, AccountLog, UndoCopy } allocation{Allocation::Png};
    Message allocation_label() const {
        return allocation == Allocation::AccountLog ? tr("Account log") :
               allocation == Allocation::UndoCopy ? tr("Undo copy") : "PNG";
    }
    ExportCapacity::Single capacity() const {
        return ExportCapacity(folder).single(prepared->size(), undo.previous.length,
                                             comparison ? SingleExportJournal::comparison_limit : 2048);
    }
    int prepare_sheet(std::unique_ptr<SingleExportJournal::Profile> &lock);
    int record_stage(SingleExportJournal::Profile &lock, const std::string &bytes,
                     const std::function<bool()> &recheck = {});
    std::function<int(Worker &, Export &)> batch_step;
    std::function<int()> before_publish;
    std::function<bool()> publication_guard;
    bool checkpoint_unchanged{};
    // Only the UI thread reads or changes the action awaiting publication.
    std::function<void()> proceed;
    std::shared_ptr<Transfer> handoff;
    std::shared_ptr<const Document> document;
    bool clipboard{};
    size_t cell_budget{};
    bool pin_comparison();
    std::unique_ptr<WallpaperHandoff::Proposal> wallpaper;
    bool use_original{};
    std::string png;
    FilePicker::SaveTarget target;
    Snapshot displayed;
    Message conflict{};
    bool target_changed() {
        conflict = target.conflict() ? tr("PNG destination or folder changed") : Message{};
        return bool(conflict);
    }
    bool confirmed{}, detached{};
    uint64_t generation{}, edit_generation{};
    Frame frame;
    std::shared_ptr<const ImagePixels> resized;
    const ImagePixels &pixels() const { return resized ? *resized : document->original; }
    int error{};
    std::atomic<bool> cancelled{false};
    enum Outcome { Preparing, Unknown, NotPublished, Published };
    std::atomic<Outcome> outcome{Preparing};
    bool retry{};
    bool pending() const { return outcome == Unknown || outcome == Published; }
    Message retry_label() const { return outcome == Unknown ? tr("Check PNG") : tr("Retry sync"); }
    // Keep the original directory pinned even across a failed inspection.
    std::unique_ptr<File> directory;
    std::string folder, temporary;
    file_version_t staged{};
    PngProof proof;
    SingleExportJournal journal;
    ExportUndoJournal undo;
    bool backup_valid{};
    int finish(SingleExportJournal::Profile &lock);
    int protect(std::unique_ptr<SingleExportJournal::Profile> &lock, const std::string &bytes);
    PngSize original;
    uint64_t lease{};
    std::shared_ptr<Recovery> snapshot;
    file_version_t checkpoint_version{};
    int copy_fd{-1};
    bool transfer(std::string &bytes, bool reading);
    static bool transfer_cell(BatchExportJournal::Codec &io, Entry &entry, bool legacy);
    bool transfer_sheet(BatchExportJournal::Codec &io, bool legacy);
    int check_sources();
    int resume(SingleExportJournal::Profile &lock);
    bool verified(int fd) const;
    int reconcile(int cause = EIO, bool inspect_only = false);
    int publication_error{};
    int resolve_publication_failure(int cause);
    void review_failure();
};

// Keep the exact frame adjacent to its version pin. Selection and page slicing
// then preserve the association even for repeated paths and hard links.
bool ImageViewerWindow::Export::transfer_cell(BatchExportJournal::Codec &io, Entry &entry, bool legacy) {
    if (!SingleExportJournal::sheet_input(io, entry.path, entry.parent, entry.version)) return false;
    if (legacy) return true;
    uint8_t present = bool(entry.edit);
    if (!io.scalar(present) || present > 1) return false;
    if (!present) return true;
    Preset cell;
    if (!io.reading) {
        const auto *selected = entry.edit->selected();
        if (!selected) return false;
        cell = {entry.edit->reference, *selected};
    }
    if (!cell.transfer(io) || !cell.frame.restorable(cell.reference)) return false;
    if (io.reading) entry.edit = SessionEdit::snapshot(cell.reference, cell.frame);
    return true;
}

bool ImageViewerWindow::Export::transfer_sheet(BatchExportJournal::Codec &io, bool legacy) {
    uint32_t count = sheet ? sheet->size() : 0;
    uint8_t background = layout.background;
    size_t active = SIZE_MAX;
    if (!io.scalar(count) || !count || count > 4096 || (legacy && !io.scalar(active)) ||
        (active != SIZE_MAX && active >= count) || !io.scalar(layout.columns) ||
        !io.scalar(layout.cell) || !io.scalar(layout.gap) || !io.scalar(background) ||
        background > PngSheet::Black || !layout.dimensions(count).valid()) return false;
    layout.background = static_cast<PngSheet::Background>(background);
    auto entries = io.reading ? std::make_shared<Files>(count) : nullptr;
    for (size_t i = 0; i < count; ++i) {
        Entry entry{};
        if (!io.reading) entry = (*sheet)[i];
        if (!transfer_cell(io, entry, legacy) ||
            entry.path == target.path || entry.path == temporary) return false;
        if (i == active) entry.edit = SessionEdit::snapshot(original, frame);
        if (io.reading) (*entries)[i] = std::move(entry);
    }
    if (io.reading) {
        sheet = std::move(entries);
        original = layout.dimensions(count);
        frame = Frame::original(original);
    }
    return true;
}

// A staged comparison is self-contained. Persist only the dimensions and
// disk identities needed to authorize a retry, never a document save lease.
bool ImageViewerWindow::Export::transfer_comparison(BatchExportJournal::Codec &io) {
    uint32_t count = inputs.size();
    if (!io.scalar(composite.width) || !io.scalar(composite.height) || !composite.valid() ||
        !io.scalar(count) || count > 2 || lease || checkpoint_version.filesystem) return false;
    if (io.reading) inputs.resize(count);
    for (auto &entry : inputs) {
        if (!io.path(entry.path, 4095) || entry.path.empty() || entry.path == target.path ||
            entry.path == temporary || !io.token(entry.parent) || !entry.parent.filesystem ||
            !io.token(entry.version) || !entry.version.filesystem) return false;
    }
    return true;
}

bool ImageViewerWindow::Export::pin_comparison() {
    auto pin = [&](const Document &doc, const Snapshot &version) {
        if (doc.detached()) return true;
        if (!doc.source_parent.filesystem || !version.version.filesystem || !doc.matches_path() ||
            target.path == doc.path || (target.version && version.matches_token(*target.version))) return false;
        inputs.push_back({{doc.path, version.token(), doc.source_parent}, version});
        return absolute(inputs.back().path);
    };
    return pin(*document, displayed) && (reference == document || pin(*reference, reference->expected));
}

int ImageViewerWindow::Export::check_sources() {
    if (!sheet && !comparison) return 0;
    for (const auto &entry : sheet ? *sheet : inputs) {
        if (cancelled) return ECANCELED;
        Snapshot named;
        if (!named.lookup(entry.path) || !S_ISREG(named.info.st_mode) || !entry.accepts(named)) {
            conflict = comparison ? tr("Comparison source changed or unavailable") : tr("Sheet source changed or unavailable");
            return EAGAIN;
        }
    }
    return 0;
}

template<class Codec> bool ImageViewerWindow::Frame::transfer(Codec &io) {
    auto &src = resize.source;
    auto &t = transform;
    auto box = crop.value_or(PngRegion{});
    uint8_t flags = t.transpose | (t.flip_x << 1) | (t.flip_y << 2) | (bool(crop) << 3) | (resize.nearest << 4);
    if (!io.scalar(flags) || flags > 31 || !io.scalar(resize.size.width) || !io.scalar(resize.size.height) ||
        !io.scalar(src.left) || !io.scalar(src.top) || !io.scalar(src.right) || !io.scalar(src.bottom) ||
        !io.scalar(box.x) || !io.scalar(box.y) || !io.scalar(box.size.width) || !io.scalar(box.size.height)) return false;
    if (io.reading) {
        t = {bool(flags & 1), bool(flags & 2), bool(flags & 4)};
        crop.reset();
        if (flags & 8) crop = box;
        resize.nearest = flags & 16;
    }
    return true;
}

bool ImageViewerWindow::Preset::record(std::string &bytes, bool reading, uint32_t core, uint32_t &slot) {
    // Bind every record to the checksummed versions, order and publication
    // nonce of this exact session. Never adapt a saved crop as a preset.
    BatchExportJournal::Codec io{bytes, reading};
    auto expected = core;
    return io.scalar(expected) && expected == core && io.scalar(slot) && transfer(io) &&
           io.finish() && bytes.size() == record_size;
}

bool ImageViewerWindow::SessionEdit::record(std::string &bytes, bool reading, uint32_t core, uint32_t &slot, size_t bound) {
    BatchExportJournal::Codec io{bytes, reading};
    // Prefer eight steps on either side, using spare slots at either end.
    if (!reading && cursor >= frames.size()) return false;
    uint8_t count = std::min(bound, frames.size());
    size_t first = std::min(frames.size() - count, cursor > bound / 2 ? cursor - bound / 2 : 0);
    uint8_t position = cursor - first;
    auto expected = core;
    if (!io.scalar(count) || !count || count > bound || !io.scalar(position) || position >= count ||
        !io.scalar(expected) || expected != core || !io.scalar(slot) ||
        !io.scalar(reference.width) || !io.scalar(reference.height) || !reference.valid()) return false;
    if (reading) {
        first = 0;
        cursor = position;
        frames.resize(count);
    }
    for (size_t i = first; i < first + count; ++i) {
        if (!frames[i].transfer(io) || !frames[i].restorable(reference)) return false;
    }
    return io.finish() && bytes.size() == record_size(count);
}

bool ImageViewerWindow::SessionEdit::restore(PngSize size, History &history) const {
    if (!(reference == size) || cursor >= frames.size() || frames.size() > history.states.size()) return false;
    for (const auto &frame : frames) if (!frame.restorable(size)) return false;
    std::copy(frames.begin(), frames.end(), history.states.begin());
    history.cursor = cursor;
    history.last = frames.size() - 1;
    return true;
}

bool ImageViewerWindow::SessionEdit::rebase(PngSize size, History &history) const {
    if (!size.valid() || !reference.valid() || !restore(reference, history)) return false;
    if (size == reference) return true;
    // Work in normalized source axes before manual orientation. Scale both
    // half-open edges independently, including crops folded into a resize.
    auto edge = [](int64_t value, int from, int to) { return (value * to + from / 2) / from; };
    for (size_t i = 0; i <= history.last; ++i) {
        auto &frame = history.states[i];
        auto &window = frame.resize.source;
        const bool native = window == SourceWindow::full(reference) && frame.resize.size == reference;
        window = {edge(window.left, reference.width, size.width), edge(window.top, reference.height, size.height),
                  edge(window.right, reference.width, size.width), edge(window.bottom, reference.height, size.height)};
        // Explicit output grids retain their pixel dimensions and grid crop.
        // Native grids follow the new source; round outwards to cover even
        // a one-pixel selection without shifting it to fit a smaller image.
        if (native) {
            frame.resize.size = size;
            if (frame.crop) {
                auto &r = *frame.crop;
                int x = r.x * size.width / reference.width, y = r.y * size.height / reference.height;
                int right = ((r.x + r.size.width) * size.width + reference.width - 1) / reference.width;
                int bottom = ((r.y + r.size.height) * size.height + reference.height - 1) / reference.height;
                r = {x, y, {right - x, bottom - y}};
            }
        }
        if (!frame.restorable(size)) return false;
    }
    return true;
}

bool ImageViewerWindow::Export::transfer(std::string &bytes, bool reading) {
    BatchExportJournal::Codec io{bytes, reading};
    const bool history = reading ? journal.slot >= SingleExportJournal::first_undo : undo.phase != ExportUndoJournal::None;
    const bool is_sheet = reading ? !history && journal.slot >= SingleExportJournal::first_sheet : bool(sheet);
    using Log = SingleExportJournal;
    const uint32_t expected = history ? 0x31555653 : is_sheet ? Log::sheet_stage : 0x31565053;
    const uint32_t comparison_magic = history ? 0x31554353 : 0x31504353; // SCU1 / SCP1
    uint32_t magic = comparison ? comparison_magic : recipe ? Log::sheet_plan : expected;
    auto previous = target.version.value_or(file_version_t{});
    if (!io.scalar(magic)) return false;
    const bool legacy = is_sheet && (magic == Log::legacy_stage || magic == Log::legacy_plan);
    if (!is_sheet && magic == comparison_magic) {
        if (reading) comparison.emplace();
    } else if (magic != expected && !legacy && !(is_sheet && magic == Log::sheet_plan)) return false;
    recipe = magic == Log::sheet_plan || magic == Log::legacy_plan;
    if (!io.path(target.path) || target.path.empty() ||
        !io.token(target.parent) || !target.parent.filesystem || !io.token(previous) ||
        !io.path(temporary) || !io.token(staged) || !io.scalar(proof.length) ||
        (recipe ? (!temporary.empty() || staged.filesystem || proof.length) :
                  (!staged.filesystem || proof.length <= 0 || proof.length > (80 << 20))) || !io.scalar(proof.checksum) ||
        !io.scalar(lease) || !io.token(checkpoint_version) || !io.scalar(edit_generation) ||
        ((!is_sheet || legacy) && (!io.scalar(original.width) || !io.scalar(original.height) ||
                                   !frame.transfer(io) || !frame.restorable(original))) ||
        (comparison && !transfer_comparison(io)) || (is_sheet && !transfer_sheet(io, legacy)) ||
        (history && (!previous.filesystem || !undo.transfer(io))) || !io.finish()) return false;
    if (reading) {
        if (previous.filesystem) target.version = previous;
        folder = parent_path(target.path);
    }
    if (recipe) return true;
    return target.path != temporary && parent_path(temporary) == folder &&
           SingleExportJournal::stage_name(temporary);
}

int ImageViewerWindow::Export::prepare_sheet(std::unique_ptr<SingleExportJournal::Profile> &lock) {
    recipe = true;
    std::string bytes;
    if (!transfer(bytes, false)) return EINVAL;
    if (int error = check_sources()) return error;
    ExportCapacity disk(folder);
    disk.original(prepared->size());
    disk.journal(bytes.size() + folder.size() + 25, recipe_size, true);
    space_preview = "PNG: " + std::to_string(prepared->size()) + " B · " + disk.sheet_preview();
    space_blocked = disk.insufficient();
    if (!confirmed || recheck || space_blocked) return 0;
    allocation = Allocation::AccountLog;
    if (rebuilding) {
        lock = std::make_unique<SingleExportJournal::Profile>(SingleExportJournal::name(journal.slot));
        if (lock->open_locked(true) != ProfileRead::Loaded || !journal.current()) return EAGAIN;
        // Redirect a paused recipe in its own slot, never leave a second
        // live intent authorizing publication at the old destination.
        std::string old;
        if (lock->snapshot([&](int fd, const std::string &) {
            file_version_t token{};
            return journal.read_record(fd, token, old) && ExportUndoJournal::same(token, journal.version);
        }) != ProfileRead::Loaded) return EAGAIN;
        if (old != bytes) {
            if (int error = record_stage(*lock, bytes)) return error;
            recipe_size = bytes.size();
        }
        allocation = Allocation::Png;
        return 0;
    }
    int error = journal.create(lock, bytes, checkpoint_unchanged, true);
    if (error == ENOSPC && !lock) {
        conflict = tr("Sheet log full; finish or forget an earlier sheet");
        error = EBUSY;
    }
    if (error && checkpoint_unchanged) journal = {};
    else if (error) conflict = tr("PNG recovery record changed");
    if (!error) {
        rebuilding = true;
        recipe_size = bytes.size();
        allocation = Allocation::Png;
    }
    return error;
}

// Replace the pinned recipe in the same locked slot. A failed promotion
// leaves the recipe resumable; an ambiguous promotion must retain the PNG.
int ImageViewerWindow::Export::record_stage(SingleExportJournal::Profile &lock, const std::string &bytes,
                                            const std::function<bool()> &recheck) {
    checkpoint_unchanged = true;
    if (lock.snapshot([&](int, const std::string &) { return journal.current(); }) != ProfileRead::Loaded)
        return EAGAIN;
    file_version_t next{};
    std::string message;
    int cause = 0;
    auto result = lock.publish([&](FILE *out) {
        cause = fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size() ? SingleExportJournal::flush(out) :
            errno ? errno : EIO;
        return !cause;
    }, {}, message, [&](int fd, const std::string &) {
        std::string check;
        return journal.read_record(fd, next, check) && check == bytes && (!recheck || recheck());
    });
    if (!cause && result != ProfileSave::Saved) cause = errno;
    checkpoint_unchanged = result == ProfileSave::Failed;
    if (!checkpoint_unchanged && next.filesystem) {
        file_version_t named{};
        if (!szpont_lversion(SingleExportJournal::path(journal.slot).c_str(), &named)) {
            if (ExportUndoJournal::same(named, next)) journal.version = next;
            else if (ExportUndoJournal::same(named, journal.version)) checkpoint_unchanged = true;
        }
    }
    if (result == ProfileSave::Saved) return 0;
    return BatchExportJournal::classify(cause) == BatchExportJournal::Failure::Clear ? EIO : cause;
}

bool ImageViewerWindow::Export::verified(int fd) const {
    Snapshot file;
    return fd >= 0 && !(comparison ? proof.verify_png(fd, cancelled, composite) : proof.verify(fd, cancelled)) &&
           file.capture(fd) && file.matches_token(staged) &&
           file.version.changes == staged.changes;
}

int ImageViewerWindow::Export::protect(std::unique_ptr<SingleExportJournal::Profile> &lock, const std::string &bytes) {
    allocation = Allocation::UndoCopy;
    if (!single) {
        if (int error = undo.capacity()) return error;
    }
    allocation = Allocation::AccountLog;
    int error = journal.create(lock, bytes, checkpoint_unchanged, false, true);
    if (error) {
        if (!checkpoint_unchanged && journal.current()) journal.retire();
        if (!lock && error == ENOSPC) conflict = tr("PNG history full; delete a backup in PNG log");
        return error;
    }
    // The preparing record can never authorize a rename. Only promote it
    // after the private copy has passed readback and the directory barrier.
    File input(target.path, O_NOFOLLOW);
    allocation = Allocation::UndoCopy;
    file_version_t now{};
    if (input.fd < 0 || fversion(input.fd, &now) || !ExportUndoJournal::same(now, *target.version)) error = EAGAIN;
    else error = undo.prepare(journal.slot, input.fd, *target.version, cancelled);
    if (error) {
        undo.discard(journal);
        checkpoint_unchanged = true;
        return error;
    }
    std::string ready;
    if (!transfer(ready, false)) {
        undo.discard(journal);
        checkpoint_unchanged = true;
        return EINVAL;
    }
    allocation = Allocation::AccountLog;
    error = record_stage(*lock, ready);
    if (error && checkpoint_unchanged) undo.discard(journal);
    return error;
}

int ImageViewerWindow::Export::finish(SingleExportJournal::Profile &lock) {
    if (!undo.phase) {
        journal.retire();
        return 0;
    }
    if (undo.phase == ExportUndoJournal::Complete || undo.phase == ExportUndoJournal::Restored)
        return sync_parent_directory(SingleExportJournal::path(journal.slot)) ? 0 :
            SingleExportJournal::storage_error(errno, EIO);
    auto prior = undo.phase;
    auto version = journal.version;
    undo.phase = prior == ExportUndoJournal::Restoring ? ExportUndoJournal::Restored : ExportUndoJournal::Complete;
    std::string bytes;
    int error = transfer(bytes, false) ? record_stage(lock, bytes) : EINVAL;
    if (error && ExportUndoJournal::same(version, journal.version)) undo.phase = prior;
    return error;
}

static constexpr uint32_t watch_mask = IN_ONLYDIR | IN_CREATE | IN_DELETE | IN_MOVE | IN_ATTRIB |
                                       IN_MODIFY | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF;

// One immutable selection per sweep. Keep directory streams across slices so
// recovery without move cookies never monopolizes the render thread.
struct ImageViewerWindow::Audit {
    static constexpr size_t max_watches = 64, max_slots = 4096, max_dirty = 256;
    using Identity = std::tuple<unsigned long, unsigned long, unsigned long>;
    static Identity key(file_version_t v) { return {v.filesystem, v.inode, v.generation}; }
    std::shared_ptr<const Files> files;
    uint64_t generation{};
    int fd{-1};
    size_t cursor{};
    Slots slots;
    std::vector<size_t> targets; // Empty for periodic and recovery sweeps.
    std::set<std::string> directories, paths;
    std::map<int, std::string> watches;
    std::map<std::string, std::string> hints;
    std::map<Identity, size_t> missing;
    std::set<size_t> problems;
    std::map<size_t, Entry> relocated;
    std::unique_ptr<DIR, decltype(&closedir)> stream{nullptr, closedir};
    bool failed{};
    bool search_missing{};
    ~Audit() { if (fd >= 0) ::close(fd); }

    void candidate(const std::string &path, const std::string *from = nullptr) {
        if (paths.count(path)) return;
        struct stat st{};
        if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) || (!from && st.st_nlink != 1)) return;
        Snapshot named, parent;
        if (!named.lookup(path) || !named.version.filesystem) return;
        auto it = missing.find(key(named.version));
        if (it == missing.end() || it->second == files->size()) return;
        size_t pos = it->second;
        const auto &entry = (*files)[pos];
        if (from && *from != entry.path) return;
        if (!parent.lookup(parent_path(path), true)) return;
        auto moved = entry;
        moved.path = path;
        moved.parent = parent.token();
        // Never bless a write bundled with a rename. Navigation still checks
        // the original version even though it now uses the new pathname.
        if (moved.accepts(named)) problems.erase(pos);
        relocated.emplace(pos, std::move(moved));
        missing.erase(it);
    }

    bool batch() {
        for (int budget = 24; budget; --budget) {
            if (cursor < (targets.empty() ? files->size() : targets.size())) {
                size_t pos = targets.empty() ? cursor : targets[cursor];
                ++cursor;
                const auto &entry = (*files)[pos];
                if (targets.empty() && (fd >= 0 || search_missing)) {
                    auto dir = parent_path(entry.path);
                    if (directories.insert(dir).second && fd >= 0 && directories.size() <= max_watches) {
                        int wd = inotify_add_watch(fd, dir.c_str(), watch_mask);
                        if (wd >= 0) watches.emplace(wd, dir);
                    }
                    if (fd >= 0 && slots.size() < max_slots) slots.emplace(entry.path, pos);
                    if (search_missing) paths.insert(entry.path);
                }
                Snapshot named;
                auto state = entry.audit(named);
                if (state != Entry::Valid) {
                    if (state == Entry::Missing && search_missing && errno == ENOENT && entry.version.filesystem) {
                        auto item = missing.emplace(key(entry.version), pos);
                        if (!item.second) item.first->second = files->size();
                    }
                    problems.insert(pos);
                }
            } else if (missing.empty() || relocated.size() >= 24) return true;
            else if (!hints.empty()) {
                auto hint = hints.begin();
                candidate(hint->second, &hint->first);
                hints.erase(hint);
            } else if (search_missing && !directories.empty()) {
                const auto &dir = *directories.begin();
                if (!stream) stream.reset(opendir(dir.c_str()));
                auto *ent = stream ? readdir(stream.get()) : nullptr;
                if (!ent) {
                    stream.reset();
                    directories.erase(directories.begin());
                } else if (strcmp(ent->d_name, ".") && strcmp(ent->d_name, "..")) {
                    candidate(dir + (dir == "/" ? "" : "/") + ent->d_name);
                }
            } else return true;
        }
        return false;
    }
};

struct ImageViewerWindow::Relocation {
    std::shared_ptr<ProfileTask> task = std::make_shared<ProfileTask>();
    std::shared_ptr<const Files> original;
    std::shared_ptr<Session> saved;
    std::string from, to;
    Snapshot root;
    size_t missing{}, changed{}, ambiguous{};

    static bool clean(const std::string &path) {
        if (path.empty() || path.front() != '/' || path.size() >= 4096 || path.find('\0') != std::string::npos)
            return false;
        if (path == "/") return true;
        for (size_t i = 1; i <= path.size();) {
            auto end = path.find('/', i);
            auto part = path.substr(i, end - i);
            if (part.empty() || part == "." || part == "..") return false;
            if (end == std::string::npos) break;
            i = end + 1;
        }
        return true;
    }

    // Reject links at every level, including a link substituting a subfolder.
    static bool directory(const std::string &path, Snapshot &result) {
        struct stat st{};
        for (size_t i = 1;;) {
            auto end = path.find('/', i);
            if (lstat(path.substr(0, end).c_str(), &st)) return false;
            if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return false; }
            if (end == std::string::npos) break;
            i = end + 1;
        }
        return result.lookup(path, true) && result.token().inode &&
               result.info.st_ino == st.st_ino && result.info.st_dev == st.st_dev;
    }

    enum Result { Match, Missing, Changed, Ambiguous };
    static Result probe(const Entry &old, Entry &candidate) {
        struct stat st{};
        if (!lstat(old.path.c_str(), &st) || errno != ENOENT) return Changed;
        Snapshot parent, image;
        if (!directory(parent_path(candidate.path), parent) || lstat(candidate.path.c_str(), &st))
            return errno == ENOENT ? Missing : Ambiguous;
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || !old.version.filesystem || !has_choice(old))
            return Ambiguous;
        File file(candidate.path, O_NOFOLLOW);
        if (!image.capture(file.fd) || image.info.st_ino != st.st_ino || image.info.st_dev != st.st_dev ||
            image.info.st_nlink != 1 || !S_ISREG(image.info.st_mode)) return Changed;
        candidate.parent = parent.token();
        if (!candidate.accepts(image)) return Changed;
        candidate.pinned = image;
        return Match;
    }

    int preview() {
        if (!directory(to, root)) return ENOTDIR;
        auto &session = *task->session;
        session.files = *original;
        std::map<Audit::Identity, size_t> occurrences;
        std::set<std::string> paths;
        for (const auto &entry : session.files) {
            ++occurrences[Audit::key(entry.version)];
            paths.insert(entry.path);
        }
        const auto prefix = from == "/" ? from : from + '/';
        const auto destination = to == "/" ? to : to + '/';
        for (size_t i = 0; i < original->size(); ++i) {
            const auto &old = (*original)[i];
            session.skipped.insert(i);
            if (old.path.compare(0, prefix.size(), prefix)) continue;
            Snapshot actual;
            auto state = old.audit(actual);
            if (state == Entry::Valid) continue;
            if (state == Entry::Changed) { ++changed; continue; }
            Entry candidate = old;
            candidate.path = destination + old.path.substr(prefix.size());
            if (!clean(candidate.path) || paths.count(candidate.path) || occurrences[Audit::key(old.version)] != 1) {
                ++ambiguous;
                continue;
            }
            switch (probe(old, candidate)) {
            case Missing: ++missing; break;
            case Changed: ++changed; break;
            case Ambiguous: ++ambiguous; break;
            case Match:
                session.files[i] = std::move(candidate);
                session.skipped.erase(i);
                ++session.repaired;
                break;
            }
        }
        return 0;
    }

    int publish() {
        // Conflict resolution may retry after this relocation job is gone.
        task->validate_tree = [to = to, root = root, original = original](const Session &session) {
            Snapshot now;
            if (!directory(to, now) || !root.same_object(now)) return false;
            for (size_t i = 0; i < original->size(); ++i) {
                if (session.skipped.count(i)) continue;
                auto check = session.files[i];
                if (probe((*original)[i], check) != Match || !check.pinned.matches_choice(session.files[i]))
                    return false;
            }
            return true;
        };
        // The profile writer repeats the accepted-slot checks under its lock.
        task->repair = true;
        int error = task->run();
        if (error == EAGAIN) error = task->run(); // settle the journal, never republish blindly
        return error;
    }
};

struct ImageViewerWindow::Import {
    CollectionInput input;
    ProjectImageScan scan;
    bool expanded{}, read{}, committing{};
    std::shared_ptr<const Files> original;
    uint64_t ticket{}, revision{}, profile{};
    std::map<size_t, BitmapSurface> previews;
    using Origin = std::pair<size_t, std::string>;
    struct Previous { Entry entry; BitmapSurface preview; bool selected; size_t rank; };
    std::map<Origin, Previous> previous;
    std::set<size_t> selected;
    static bool matches_manifest(const FilePicker::OpenFile &file, const Snapshot &opened) {
        Snapshot parent;
        return S_ISREG(opened.info.st_mode) && opened.matches_token(file.version) &&
               opened.version.changes == file.version.changes && parent.lookup(parent_path(file.path), true) &&
               parent.matches_token(file.parent) && parent.version.changes == file.parent.changes;
    }

    bool source_current() const {
        if (input.sources.empty()) return true;
        if (input.base && !input.base->unchanged()) return false;
        for (const auto &source : input.sources) if (source.manifest) {
            File file(source.file.path, O_NOFOLLOW);
            Snapshot named;
            if (!named.capture(file.fd) || !matches_manifest(source.file, named)) return false;
        }
        return true;
    }

    Message read_sources() {
        // A render revision can supersede a failed read before its error is delivered.
        input.records.clear();
        input.bytes = 0;
        input.truncated = false;
        for (size_t i = 0; i < input.sources.size(); ++i) {
            const auto &source = input.sources[i];
            const auto &choice = source.file;
            size_t first = input.records.size();
            if (first == CollectionInput::max_records) {
                input.records.push_back({choice.path, tr("4096 record limit exceeded; rest omitted")});
                input.truncated = true;
            } else if (!source.manifest && choice.path.size() > CollectionInput::max_bytes - input.bytes) {
                input.records.push_back({choice.path, tr("512 KiB path limit exceeded; rest omitted")});
                input.truncated = true;
            } else if (!source.manifest) {
                input.bytes += choice.path.size();
                input.records.push_back({choice.path, {}});
            } else {
                File file(choice.path, O_NOFOLLOW);
                Snapshot before, after;
                if (!before.capture(file.fd) || !matches_manifest(choice, before))
                    return tr("List changed or unavailable; select it again") + ": " + choice.path;
                input.read_from(file.fd);
                if (!after.capture(file.fd) || !before.matches(after) || !matches_manifest(choice, after))
                    return tr("List changed while reading; select it again") + ": " + choice.path;
            }
            for (size_t j = first; j < input.records.size(); ++j) input.records[j].origin = i;
            if (input.truncated) break;
        }
        read = true;
        return source_current() ? Message{} : tr("Source changed; review files again");
    }
    Files approved;
    std::map<size_t, Entry> verified;
    std::set<size_t> retryable;
    std::vector<size_t> issues;
    size_t cursor{};
    // Reserve the SVW1 session header and checksum, then account for
    // absolute names and both tokens plus stat fields in Session::encode.
    static constexpr size_t header = 4 * sizeof(uint32_t) + sizeof(uint64_t) + sizeof(uint8_t) +
                                     sizeof(float) + 2 * sizeof(double);
    static constexpr size_t per_file = sizeof(uint32_t) + 8 * sizeof(uint64_t) + sizeof(mode_t) +
                                       sizeof(off_t) + 2 * (sizeof(time_t) + sizeof(long));
    size_t remaining = CollectionInput::max_bytes - header;

    struct Clipboard {
        X11Backend::SelectionData data;
        std::vector<file_version_t> versions;
        std::set<Audit::Identity> identities;
        std::set<std::string> paths;
        bool cut{};
    };
    std::unique_ptr<Clipboard> clipboard;

    Message prepare_clipboard() {
        auto &clip = *clipboard;
        auto &data = clip.data;
        auto &records = input.records;
        if (data.format == FileSelection::native) {
            // Native records and their version tokens are positional: reject
            // malformed groups as a unit rather than losing that binding.
            FileSelection selection;
            if (FileSelection::decode(data, CollectionInput::max_records, selection))
                return tr("Invalid or oversized Szponter selection");
            clip.cut = selection.cut;
            for (auto &file : selection.files) {
                records.push_back({std::move(file.path), {}});
                clip.versions.push_back(file.version);
            }
        } else {
            std::string_view bytes(data.bytes);
            if (bytes.find('\0') != bytes.npos) return tr("Invalid clipboard file list");
            auto line = [&] {
                auto end = bytes.find('\n');
                auto value = bytes.substr(0, end);
                bytes.remove_prefix(value.size() + (end != bytes.npos));
                if (!value.empty() && value.back() == '\r') value.remove_suffix(1);
                return value;
            };
            if (data.format == FileSelection::gnome) {
                auto action = line();
                if (action != "copy" && action != "cut") return tr("Invalid clipboard action");
                clip.cut = action == "cut";
            } else if (data.format != FileSelection::uris) return tr("Unsupported clipboard format");
            while (!bytes.empty()) {
                auto uri = line();
                if (uri.empty() || (data.format == FileSelection::uris && uri.front() == '#')) continue;
                if (records.size() == CollectionInput::max_records) return tr("More than 4096 clipboard entries");
                CollectionInput::Record row;
                if (!FileSelection::local_uri(uri, row.path)) {
                    row.path = "URI #" + std::to_string(records.size() + 1);
                    row.error = tr("Invalid or non-local document URI");
                }
                records.push_back(std::move(row));
            }
        }
        if (records.empty()) return tr("Empty clipboard file list");
        std::string().swap(data.bytes);
        for (const auto &entry : *original) {
            auto path = entry.path;
            if (!absolute(path) || per_file + path.size() > remaining) return tr("Collection exceeds save limits");
            remaining -= per_file + path.size();
            clip.paths.insert(std::move(path));
            clip.identities.insert(Audit::key(entry.version));
        }
        return {};
    }
};

// Independent, replaceable render and directory requests. The worker
// owns no Window references. Only it populates a new document's original;
// after the first handoff that surface is immutable.
// A report row owns its own revision evidence. Never resolve it through a
// collection index (the collection may even be empty after a restart).
struct ImageViewerWindow::ExportPair {
    Files files;
    PngProof proof;
    PngSize source, output;

    Message check(bool png) const {
        const auto &entry = files[png];
        Message unknown = png ? tr("PNG cannot be verified") : tr("Original cannot be verified");
        Message changed = png ? tr("PNG changed") : tr("Original changed");
        auto unavailable = [&] {
            if (errno == ENOENT || errno == ENOTDIR) return png ? tr("PNG missing") : tr("Original missing");
            return errno == ELOOP ? changed : unknown;
        };
        if (!entry.version.filesystem || !has_choice(entry) || (!png && !entry.pinned.version.filesystem))
            return unknown;
        Snapshot parent, disk;
        if (!parent.lookup(parent_path(entry.path), true)) return unavailable();
        if (!parent.matches_token(entry.parent)) return changed;
        File file(entry.path, png ? O_NOFOLLOW : 0, entry.base.get());
        if (file.fd < 0) return unavailable();
        if (!disk.capture(file.fd) || !disk.version.filesystem) return unknown;
        if (!S_ISREG(disk.info.st_mode) || !entry.accepts(disk) ||
            (png && (disk.info.st_size != proof.length || disk.info.st_nlink != 1))) return changed;
        return {};
    }
    Message status() const {
        if (auto error = check(false)) return error;
        return check(true);
    }
};

struct ImageViewerWindow::Worker {
    struct Index {
        std::string directory;
        uint64_t generation{};
        std::unique_ptr<DIR, decltype(&closedir)> dir{nullptr, closedir};
        std::set<std::string> entries;
        std::vector<const std::string *> order;
        Snapshot target;
        std::string renamed;
        bool failed{};

        static std::shared_ptr<const Files> selection(const Files &paths,
            const std::atomic<uint64_t> &generation, uint64_t ticket);
    };
    struct Job {
        Base probe_base;
        PngSize *measure{};
        std::shared_ptr<Document> document;
        uint64_t generation{}, revision{};
        View view;
        std::shared_ptr<const ImagePixels> resized;
        Rect canvas;
        Rect bounds{};
        int margin{};
        BitmapSurface surface;
        Point offset{};
        Message error{};
        size_t tile_position{};
        bool thumbnail{}, validate{}, unchanged{}, conflict{}, opening{}, restoring{}, probe{}, invalid_edit{};
        // A pair is published as one revision, never two independent panes.
        std::unique_ptr<Job> peer;
        std::shared_ptr<const ExportPair> report;
        size_t budget{};
        bool comparing{}, external_reference{}, pixels_only{};
        std::shared_ptr<const SessionEdit> rebase;
        bool raw_reference{}, beside{};
        std::optional<PngComparison> composite;
    };
    pthread_t thread{};
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
    std::atomic<uint64_t> generation{0}, revision{0};
    std::unique_ptr<Job> pending, ready;
    // UI thread only: retain the provisional frame until Apply or Cancel.
    std::unique_ptr<Job> preview;
    std::shared_ptr<Export> pending_export, ready_export;
    std::unique_ptr<Checkpoint> checkpoints;
    std::unique_ptr<Checkpoint> completed;
    std::unique_ptr<Index> pending_index, ready_index;
    std::unique_ptr<Audit> pending_audit, ready_audit;
    std::atomic<uint64_t> audit_generation{0};
    std::set<std::string> retired;
    std::atomic<uint64_t> index_generation{0};
    bool stopping{}, started{};
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    bool obsolete(const Job &job) const {
        return generation.load() != job.generation || (decoder_cancelled && decoder_cancelled->load());
    }
    bool stale(const Job &job) const { return obsolete(job) || revision.load() != job.revision; }
    bool decode(Job &job);
    bool decode_pixels(Job &job, std::string &encoded);
    bool decode_collection(Job &job);
    void inspect_import(Job &job, Import &list);
    void render(Job &job);
    int save(Export &job);
    int compose(Export &job, ImagePixels &canvas);
    bool read_batch(Index &index);

    void retire(std::set<std::string> &entries) {
        if (entries.empty()) return;
        std::set<std::string> previous;
        pthread_mutex_lock(&mutex);
        previous.swap(retired);
        retired.swap(entries);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    void run() {
        std::unique_ptr<Index> index;
        std::unique_ptr<Audit> audit;
        for (;;) {
            std::set<std::string> discarded;
            pthread_mutex_lock(&mutex);
            while (!checkpoints && !pending && !pending_export && !pending_index && !index && !audit && !pending_audit &&
                   retired.empty() && !stopping)
                pthread_cond_wait(&wake, &mutex);
            if (checkpoints) {
                auto task = std::move(checkpoints);
                checkpoints = std::move(task->next);
                pthread_mutex_unlock(&mutex);
                try {
                    task->error = task->run();
                    // Reconcile once immediately. A completed publication or
                    // unlink only needs observation and a durability barrier.
                    if (task->error && task->record && (task->record->dirty || task->record->from != Recovery::none))
                        task->error = task->run();
                } catch (const std::bad_alloc &) { task->error = ENOMEM; }
                pthread_mutex_lock(&mutex);
                auto *tail = &completed;
                while (*tail) tail = &(*tail)->next;
                *tail = std::move(task);
                pthread_mutex_unlock(&mutex);
                while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
                continue;
            }
            if (stopping) {
                pthread_mutex_unlock(&mutex);
                return;
            }
            auto output = std::move(pending_export);
            auto job = output ? nullptr : std::move(pending);
            auto replacement = std::move(pending_index);
            auto sweep = std::move(pending_audit);
            discarded.swap(retired);
            pthread_mutex_unlock(&mutex);
            if (replacement) index.swap(replacement);
            if (sweep) audit.swap(sweep);
            if (audit && audit->generation != audit_generation) audit.reset();
            if (output) {
                try {
                    if (output->batch_step || output->sheet) {
                        decoder_generation = &generation;
                        decoder_cancelled = &output->cancelled;
                        decoder_ticket = output->generation;
                    }
                    output->error = output->batch_step ? output->batch_step(*this, *output) : save(*output);
                    if (output->error && !output->pending() && !output->cancelled && !output->conflict &&
                        !output->target.path.empty() && !output->batch_step && !output->clipboard && !output->wallpaper)
                        output->review_failure();
                }
                catch (const std::bad_alloc &) { output->error = ENOMEM; }
                decoder_generation = nullptr;
                decoder_cancelled = nullptr;
                decoder_budget = decoder_limit;
                pthread_mutex_lock(&mutex);
                ready_export = std::move(output);
                pthread_mutex_unlock(&mutex);
                while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
                continue;
            }
            if (!job && audit) {
                try {
                    if (!audit->batch()) continue;
                } catch (const std::bad_alloc &) { audit->failed = true; }
                audit->stream.reset();
                audit->paths.clear();
                audit->directories.clear();
                audit->hints.clear();
                audit->missing.clear();
                if (audit->fd >= 0) { ::close(audit->fd); audit->fd = -1; }
                pthread_mutex_lock(&mutex);
                bool publish = audit_generation == audit->generation;
                if (publish) ready_audit.swap(audit);
                pthread_mutex_unlock(&mutex);
                if (publish) while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
                audit.reset();
                continue;
            }
            if (!job) {
                if (!index) continue;
                try {
                    if (!read_batch(*index)) continue;
                } catch (const std::bad_alloc &) { index->failed = true; }
                index->dir.reset();
                pthread_mutex_lock(&mutex);
                bool publish = index_generation.load() == index->generation;
                if (publish) ready_index.swap(index);
                pthread_mutex_unlock(&mutex);
                if (publish) while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
                index.reset();
                continue;
            }
            if (stale(*job)) continue;
            decoder_generation = &generation;
            decoder_ticket = job->generation;
            try { render(*job); }
            catch (const std::bad_alloc &) { job->error = tr("Not enough memory for image"); }
            decoder_budget = decoder_limit;
            decoder_generation = nullptr;
            pthread_mutex_lock(&mutex);
            if (!stale(*job)) ready = std::move(job);
            pthread_mutex_unlock(&mutex);
            if (!job) {
                while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
            }
        }
    }

    Worker() {
        pthread_attr_t attr;
        if (fd < 0 || pthread_attr_init(&attr)) return;
        if (!pthread_attr_setstacksize(&attr, 512 * 1024)) {
            started = !pthread_create(&thread, &attr, [](void *self) -> void * {
                static_cast<Worker *>(self)->run();
                return nullptr;
            }, this);
        }
        pthread_attr_destroy(&attr);
    }

    void stop() {
        pthread_mutex_lock(&mutex);
        stopping = true;
        ++revision;
        ++generation;
        ++index_generation;
        ++audit_generation;
        pending_audit.reset();
        ready_audit.reset();
        pending.reset();
        pending_index.reset();
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
    }

    ~Worker() {
        stop();
        if (started) pthread_join(thread, nullptr);
        if (fd >= 0) ::close(fd);
        pthread_cond_destroy(&wake);
        pthread_mutex_destroy(&mutex);
    }
};

struct ImageViewerWindow::Comparison {
    std::vector<std::shared_ptr<const ExportPair>> exports;
    size_t position{};
    Message issue{};
    std::shared_ptr<const SessionEdit> rebase;
    bool launched_pair{};
    bool raw_reference{}, reviewed{};
    PngComparison layout;
    bool moving_divider{};
    std::shared_ptr<Document> reference;
    std::unique_ptr<Worker::Job> ready;
    TimerId timer{};
    Message label;
    bool split{true}, fit{true}, show_reference{}, changed{}, source_changed{};
    // Zoom relative to each pane's fit; pan in fractions of displayed axes.
    double zoom{1}, x{}, y{};
    int drag_width{}, drag_height{};
};

void ImageViewerWindow::checkpoint(bool remove) try {
    if (current_ && current_->collection) return checkpoint_collection(remove);
    if (!current_ || (remove && !current_->recovery)) return;
    auto task = std::make_unique<Checkpoint>();
    if (!current_->recovery) current_->recovery = std::make_shared<Recovery>();
    task->record = current_->recovery;
    task->generation = edit_generation_;
    if (!remove) {
        task->document = current_; // Only original RGBA is read by the writer.
        task->view = painted_;
        task->source.view = painted_;
        task->saved_frame = current_->saved_frame;
        if (current_->recovered_source) task->source.files.push_back(*current_->recovered_source);
        else if (!current_->detached() && current_->source_parent.inode)
            task->source.files.push_back({{current_file_, displayed_.token(), current_->source_parent}, displayed_});
    } else current_->recovery.reset();
    enqueue(std::move(task));
} catch (const std::bad_alloc &) { fail(tr("recovery"), tr("Not enough memory for snapshot")); }

void ImageViewerWindow::dispatch(std::function<int()> work, std::function<void(int)> finish) {
    auto task = std::make_unique<Checkpoint>();
    task->work = std::move(work);
    task->finish = std::move(finish);
    enqueue(std::move(task));
}

void ImageViewerWindow::enqueue(std::unique_ptr<Checkpoint> task) {
    if (task->record) {
        auto *old = &failed_;
        while (*old && (*old)->record != task->record) old = &(*old)->next;
        if (*old) { auto removed = std::move(*old); *old = std::move(removed->next); }
    }
    // Serialize retirement behind any in-flight write. Coalesce only queued
    // snapshots for the same lease, never independent profile operations.
    pthread_mutex_lock(&worker_->mutex);
    auto *link = &worker_->checkpoints;
    while (*link && (!task->record || (*link)->record != task->record)) link = &(*link)->next;
    if (*link) task->next = std::move((*link)->next);
    else ++outstanding_;
    link->swap(task);
    pthread_cond_signal(&worker_->wake);
    pthread_mutex_unlock(&worker_->mutex);
}

void ImageViewerWindow::retry_recovery() {
    while (failed_) {
        auto task = std::move(failed_);
        failed_ = std::move(task->next);
        enqueue(std::move(task));
    }
    recovery_error_ = tr("Retrying recovery storage…");
    update();
}

bool ImageViewerWindow::session_current(uint64_t ticket) const {
    return worker_ && !worker_->stopping && worker_->generation == ticket;
}

bool ImageViewerWindow::worker_available() const {
    return worker_ && worker_->started && !worker_->stopping;
}

uint64_t ImageViewerWindow::worker_ticket() const { return worker_->generation.load(); }
uint64_t ImageViewerWindow::worker_revision() const { return worker_->revision.load(); }

#include "CollectionMerge.hpp"

ImageViewerWindow::ImageViewerWindow(int width, int height)
    : ViewerWindow(Size{ui_px(width), ui_px(height)}, tr("Image Viewer")) {
    set_app_id("szpontview");
    auto button = [this](Message name, std::function<void()> action) {
        auto control = std::make_shared<ViewButton>(name);
        control->on_click.connect([this, action = std::move(action)] { if (!relocating_) action(); });
        controls_.push_back(control);
        add_child(control);
    };
    button(tr("Open"), [this]() { choose_file(); });
    button(tr("Prev"), [this]() { if (comparison_) step_export_pair(-1); else prev_image(); });
    button(tr("Next"), [this]() { if (comparison_) step_export_pair(1); else next_image(); });
    button("−", [this]() { zoom_out(); });
    button("+", [this]() { zoom_in(); });
    button(tr("Fit"), [this]() { zoom_fit(); });
    button("100%", [this]() { zoom_actual(); });
    button("−90°", [this] { edit_orientation(Edit::Left); });
    button("+90°", [this] { rotate_90(); });
    button(tr("Flip H"), [this] { edit_orientation(Edit::Horizontal); });
    button(tr("Flip V"), [this] { edit_orientation(Edit::Vertical); });
    button(tr("Reset"), [this] { edit_orientation(Edit::Reset); });
    button(tr("Undo"), [this] { edit_orientation(Edit::Undo); });
    button(tr("Redo"), [this] { edit_orientation(Edit::Redo); });
    button(tr("Resize"), [this]() { choose_resize(); });
    button(tr("Crop"), [this] { toggle_crop(); });
    button(tr("Play F6"), [this] { toggle_slides(); });
    play_button_ = controls_.back();
    button(tr("Stop"), [this] { stop_slides(); });
    button(tr("Delay 5s"), [this] { change_delay(); });
    delay_button_ = controls_.back();
    button(tr("Loop off"), [this] { toggle_loop(); });
    loop_button_ = controls_.back();
    button(tr("Forward"), [this] {
        local_direction_ = true;
        playback_forward_ = !playback_forward_;
        direction_button_->set_text(playback_forward_ ? tr("Forward") : tr("Reverse"));
    });
    direction_button_ = controls_.back();
    button(tr("Defaults…"), [this] { show_defaults(); });
    defaults_button_ = controls_.back();
    read_defaults();
    button(tr("Collections"), [this] { browse_collections(); });
    button(tr("Repair tree…"), [this] { choose_tree(); });
    button(tr("Save list"), [this] { stop_slides(); save_collection(false); });
    button(tr("Import NUL"), [this] { choose_list_import(); });
    button(tr("Export NUL"), [this] {
        stop_slides();
        if (refresh_blocked() || !worker_available()) return;
        if (!current_ || current_->detached()) return (void)fail(tr("Export NUL"), tr("Open a disk image first"));
        choose_list_mode(parent_path(current_file_), [this](Base base) { choose_list_export(std::move(base)); });
    });
    button(tr("Resume"), [this] {
        stop_slides();
        if (failed_ && !outstanding_) { retry_recovery(); return; }
        if (profile_busy_ || closing_ || refresh_blocked()) return;
        if (pending_profile_) { resolve_profile(false); return; }
        review_recovery(false);
    });
    button(tr("Clear list"), [this] {
        stop_slides();
        if (!closing_ && !profile_busy_ && !refresh_blocked())
            confirm_->present(tr("Clear saved collection?"), tr("Forget the saved list, view and edits. Images stay on disk."),
                              tr("Clear"), [this] { save_collection(true); });
    });
    button(tr("Presets…"), [this] { choose_presets(); });
    button(tr("Batch PNG"), [this] { choose_batch(); });
    button(tr("Originals…"), [this] { choose_batch({}, true); });
    button(tr("Rename/move F2"), [this] { rename_sources(); });
    rename_button_ = controls_.back();
    button(tr("Sheet PNG"), [this] { choose_sheet(); });
    button(tr("PNG log"), [this] {
        stop_slides();
        if (checking_png_ || refresh_blocked() || !worker_available()) return;
        if (pending_sync_) return resolve_sync({});
        confirm_->present(tr("PNG log"), tr("Review replacements and their backups, or resume other exports."),
            tr("Replacements"), [this] { review_png(SingleExportJournal::first_undo); },
            tr("Other exports"), [this] { review_png(); });
    });
    recovery_button_ = controls_.back();
    button(tr("Wallpaper…"), [this] { choose_wallpaper(); });
    button(tr("Copy PNG"), [this] { copy_image(); });
    button(tr("Add PNG"), [this] { paste_image(true); });
    button(tr("Find PNGs"), [this] { append_png(); });
    button(tr("Remove"), [this] { remove_image(); });
    button(tr("Copy files…"), [this] { choose_file_copy(); });
    button(tr("Open with…"), [this] { choose_transfer(false); });
    button(tr("Show in folder"), [this] { choose_transfer(true); });
    compare_button_ = controls_.size();
    button(tr("vs Original"), [this] { begin_comparison(false); });
    button(tr("vs Disk"), [this] { begin_comparison(true); });
    button(tr("Compare…"), [this] { choose_reference(); });
    button(tr("Side by side"), [this] { switch_comparison(true); });
    button("A/B", [this] { switch_comparison(false); });
    button(tr("Wipe"), [this] {
        if (comparison_ && comparison_->rebase) confirm_rebase(true);
        else compose_comparison(PngComparison::Wipe);
    });
    button(tr("Difference"), [this] {
        if (comparison_ && comparison_->rebase) confirm_rebase(false);
        else compose_comparison(PngComparison::Difference);
    });
    button(tr("BG: alpha"), [this] {
        if (!comparison_ || exporting_) return;
        auto &layout = comparison_->layout;
        layout.background = layout.background == PngSheet::Transparent ? PngSheet::White :
                            layout.background == PngSheet::White ? PngSheet::Black : PngSheet::Transparent;
        controls_[compare_button_ + 7]->set_text(layout.background == PngSheet::White ? tr("BG: white") :
            layout.background == PngSheet::Black ? tr("BG: black") : tr("BG: alpha"));
        if (!comparison_->exports.empty() && layout.mode == PngComparison::Beside) update();
        else compose_comparison(layout.mode);
    });
    button(tr("End compare"), [this] { end_comparison(); });
    for (size_t i = compare_button_ + 3; i < controls_.size(); ++i) controls_[i]->set_enabled(false);
    button(tr("Save PNG copy"), [this]() { if (exporting_) cancel_export(); else choose_export(); });
    confirm_ = std::make_shared<ViewDialog>();
    add_child(confirm_);
    refresh_style();
    set_close_guard([this] {
        const bool defer_defaults = std::exchange(defer_defaults_close_, false);
        stop_slides();
        if (comparison_ && (exporting_ || confirm_->is_visible() || (picker_ && picker_->is_visible()))) {
            if (exporting_) cancel_export();
            return false;
        }
        end_comparison();
        if (batch_window_ && batch_window_->is_visible()) return false;
        for (const auto &window : result_windows_)
            if (window->is_visible()) return fail(tr("Batch export"), tr("Close the result collection first"));
        if (sheet_window_ && sheet_window_->is_visible()) return false;
        if (transfer_window_ && transfer_window_->is_visible()) return false;
        if (writing_list_) { writing_list_->cancel(); return false; }
        if (project_) { cancel_project(); return false; }
        if (library_window_ && library_window_->is_visible()) return false;
        if (confirm_->is_visible() || (picker_ && picker_->is_visible()) ||
            (resize_options_ && resize_options_->is_visible())) return false;
        if (transforming()) {
            confirm_->present(tr("Transformation in progress"), tr("Cancel the transformation and close?"),
                              tr("Cancel edit"), [this] { cancel_transform(); close(); });
            return false;
        }
        if (exporting_) {
            // A file export resumes only after newer edits have been saved
            // or explicitly discarded. Clipboard copies still need the guard.
            if (exporting_->wallpaper) { cancel_export(); return false; }
            if (!exporting_->cancelled) exporting_->proceed = [this, copy = exporting_->clipboard] {
                if (!copy) {
                    if (current_ && !current_->collection) checkpoint(true);
                    unsaved_ = false;
                }
                close();
            };
            return false;
        }
        // A list conflict can cancel closing or lead to another open. Keep
        // the image dirty and its recovery lease intact until that is settled.
        if (outstanding_) {
            closing_ = true;
            cancel_paste();
            cancel_open();
            return false;
        }
        if (pending_profile_) { resolve_profile(true); return false; }
        if (!needs_resolution() && !collection_dirty_) {
            if (failed_ && !abandon_) {
                confirm_->present(tr("Recovery storage not confirmed"), recovery_error_, tr("Retry"),
                    [this] { closing_ = true; retry_recovery(); }, tr("Close anyway"), [this] { abandon_ = true; close(); });
                return false;
            }
            if (pending_defaults_ && !defer_defaults && worker_available()) {
                confirm_->present(tr("Defaults not confirmed"), defaults_error_ + tr("\nReview the intent before closing?"),
                    tr("Review"), [this] { show_defaults(); }, tr("Keep and close"), [this] {
                        defer_defaults_close_ = true;
                        close();
                    });
                return false;
            }
            return true;
        }
        cancel_paste();
        cancel_open();
        confirm_discard([this] { checkpoint(true); collection_dirty_ = unsaved_ = false; close(); });
        return false;
    });
    on_close.connect([this] {
        stop_worker();
        stop_monitor();
        if (picker_ && picker_->is_visible()) picker_->close();
    });
    worker_ = std::make_unique<Worker>();
    if (worker_->started) {
        defaults_timer_ = Application::instance()->set_interval(1200, [this] { observe_defaults(); });
        thumbnails_ = std::make_unique<Worker>();
        if (thumbnails_->started)
            Application::instance()->watch_fd(thumbnails_->fd, callbacks_.while_open([this] { receive_tile(); }));
        Application::instance()->watch_fd(worker_->fd, callbacks_.while_open([this] { receive_render(); }));
        scan_png();
        set_file_drop_handler([this](const std::vector<std::string> &paths) {
            if (worker_->stopping || confirm_->is_visible() ||
                (picker_ && picker_->is_visible())) return false;
            return open_files(paths);
        });
    }
}

ImageViewerWindow::~ImageViewerWindow() {
    stop_worker();
    stop_monitor();
}

void ImageViewerWindow::stop_worker() {
    if (defaults_timer_) Application::instance()->cancel_timer(std::exchange(defaults_timer_, 0));
    if (!worker_ || worker_->stopping) return;
    end_comparison(false);
    cancel_slide_timer();
    set_file_drop_handler({});
    cancel_paste();
    cancel_export();
    if (worker_->started) Application::instance()->unwatch_fd(worker_->fd);
    if (thumbnails_) {
        if (thumbnails_->started) Application::instance()->unwatch_fd(thumbnails_->fd);
        thumbnails_->stop();
    }
    // Let close return immediately; destruction joins after the UI loop exits.
    worker_->stop();
}

void ImageViewerWindow::choose_file() {
    stop_slides();
    if (closing_ || confirm_->is_visible() || exporting_ || worker_->stopping || transforming() ||
        (resize_options_ && resize_options_->is_visible())) return;
    cancel_paste();
    cancel_open();
    if (picker_ && picker_->is_visible()) picker_->close();
    // FilePicker retranslates its filter labels from canonical English IDs.
    std::vector<FilePicker::Filter> filters{
        {"Images", {std::begin(image_extensions), std::end(image_extensions)}}
    };
    picker_ = std::make_shared<ViewPicker>(tr("Open Images"), false, current_file_, this, std::move(filters));
    picker_->set_multiple(true);
    picker_->on_paths.connect([this, ticket = worker_->generation.load()](const Collection &files) {
        if (worker_->stopping || ticket != worker_->generation || files.empty()) return;
        open_approved(files);
    });
    picker_->show();
}

void ImageViewerWindow::choose_reference() try {
    if (!current_ || comparison_ || refresh_blocked() || profile_busy_ || !worker_available() ||
        (batch_window_ && batch_window_->is_visible())) return;
    stop_slides();
    std::vector<FilePicker::Filter> filters{
        {"Images", {std::begin(image_extensions), std::end(image_extensions)}}
    };
    picker_ = std::make_shared<ViewPicker>(tr("Compare with image"), false, current_file_, this, std::move(filters));
    picker_->set_multiple(true); // on_paths delivers the approved file and parent versions.
    picker_->on_paths.connect([this, ticket = worker_ticket()](const Collection &files) {
        if (!session_current(ticket)) return;
        if (files.size() != 1) { fail(tr("comparison"), tr("Select one reference image")); return; }
        begin_comparison(false, &files.front());
    });
    picker_->show();
} catch (const std::bad_alloc &) {
    fail(current_label(), tr("Not enough memory for file picker"));
}

void ImageViewerWindow::begin_comparison(bool disk, const FilePicker::OpenFile *choice) try {
    if (!current_ || !worker_available() || refresh_blocked() || profile_busy_ || navigation_pending_ ||
        (batch_window_ && batch_window_->is_visible())) return;
    if (pending_sync_) return resolve_sync({});
    stop_slides();
    auto pair = std::make_unique<Comparison>();
    pair->reference = current_;
    pair->label = tr("Original");
    if (disk || choice) {
        if (disk && current_->detached()) {
            fail(current_label(), tr("No linked disk file; use Compare…"));
            return;
        }
        pair->reference = std::make_shared<Document>();
        auto &doc = *pair->reference;
        doc.path = choice ? choice->path : current_file_;
        if (!doc.expected.lookup(doc.path) || !S_ISREG(doc.expected.info.st_mode) ||
            (choice && !doc.expected.matches_choice(*choice))) {
            fail(doc.path, tr("Comparison file changed or unavailable"));
            return;
        }
        doc.require_version = true;
        if (choice) doc.collection = std::make_shared<Files>(1, Entry{*choice, {}});
        pair->label = disk ? tr("Disk") : filename_only(doc.path);
    }
    show_comparison(std::move(pair));
} catch (const std::bad_alloc &) {
    end_comparison();
    fail(current_label(), tr("Not enough memory for comparison"));
}

void ImageViewerWindow::show_comparison(std::unique_ptr<Comparison> pair) {
    comparison_ = std::move(pair);
    is_dragging_ = false;
    if (comparison_->exports.empty()) view_ = painted_;
    if (thumbnails_) ++thumbnails_->generation;
    tile_pending_ = false;
    for (size_t i = 0; i < controls_.size(); ++i)
        controls_[i]->set_enabled((i >= 3 && i <= 6) || i >= compare_button_ + 3);
    rename_button_->set_enabled(comparison_->exports.empty() && !comparison_->rebase);
    if (!comparison_->exports.empty()) {
        controls_[1]->set_enabled(comparison_->exports.size() > 1);
        controls_[2]->set_enabled(comparison_->exports.size() > 1);
        controls_.back()->set_enabled(false);
        batch_window_->hide();
    } else if (comparison_->rebase) {
        controls_[compare_button_ + 5]->set_text(tr("Apply edits"));
        controls_[compare_button_ + 6]->set_text(tr("Reload raw"));
        controls_[compare_button_ + 7]->set_enabled(false);
        controls_.back()->set_enabled(!comparison_->raw_reference);
        controls_.back()->set_text(tr("Save old PNG"));
    } else controls_.back()->set_text(tr("Export pair…"));
    if (comparison_->exports.empty()) {
        notice_.clear();
        status_.clear();
    }
    comparison_->timer = Application::instance()->set_interval(1500, [this] { check_reference(); });
    request_render();
    update();
}

void ImageViewerWindow::step_export_pair(int direction) {
    if (!comparison_ || comparison_->exports.size() < 2) return;
    auto &pair = *comparison_;
    ++worker_->generation;
    pair.position = (pair.position + pair.exports.size() + direction) % pair.exports.size();
    pair.ready.reset();
    pair.issue.clear();
    pair.moving_divider = is_dragging_ = false;
    pair.fit = true;
    pair.zoom = 1;
    pair.x = pair.y = 0;
    request_render();
    update();
}

void ImageViewerWindow::check_reference() try {
    if (!comparison_ || !comparison_->ready) return;
    auto &pair = *comparison_;
    if (!pair.exports.empty()) {
        if (auto issue = pair.exports[pair.position]->status()) {
            ++worker_->revision;
            pair.ready.reset();
            pair.moving_divider = is_dragging_ = false;
            pair.issue = issue;
            update();
        }
        return;
    }
    // Keep the verified pixels pinned even if either path is replaced.
    Snapshot now;
    const bool source_changed = !current_->detached() && (!now.lookup(current_file_) || !displayed_.matches(now));
    const bool changed = pair.reference != current_ && !pair.reference->matches_path();
    if (pair.rebase) {
        if (changed && !pair.changed) {
            pair.changed = true;
            controls_[compare_button_ + 5]->set_enabled(false);
            controls_[compare_button_ + 6]->set_enabled(false);
            update();
        }
        return;
    }
    if (source_changed == pair.source_changed && changed == pair.changed) return;
    pair.source_changed = source_changed;
    pair.changed = changed;
    update();
} catch (const std::bad_alloc &) {
    if (comparison_) comparison_->changed = true;
    update();
}

void ImageViewerWindow::end_comparison(bool redraw) {
    if (!comparison_) return;
    if (redraw && exporting_) return cancel_export();
    if (redraw && pending_sync_) return resolve_sync({});
    if (comparison_->timer) Application::instance()->cancel_timer(comparison_->timer);
    ++worker_->generation;
    ++worker_->revision;
    const bool report = !comparison_->exports.empty();
    comparison_.reset();
    is_dragging_ = false;
    if (!redraw) return;
    controls_[compare_button_ + 5]->set_text(tr("Wipe"));
    controls_[compare_button_ + 6]->set_text(tr("Difference"));
    controls_[compare_button_ + 7]->set_text(tr("BG: alpha"));
    controls_.back()->set_text(tr("Save PNG copy"));
    for (size_t i = 0; i < controls_.size(); ++i)
        controls_[i]->set_enabled(i < compare_button_ + 3 || i + 1 == controls_.size());
    request_render();
    request_tile();
    update();
    if (report) batch_window_->show();
}

void ImageViewerWindow::switch_comparison(bool split) {
    if (!comparison_ || exporting_) return;
    auto &pair = *comparison_;
    is_dragging_ = false;
    pair.moving_divider = false;
    controls_[compare_button_ + 7]->set_enabled(!pair.rebase);
    pair.show_reference = !split && !pair.show_reference;
    if (pair.split != split || pair.layout.mode != PngComparison::Beside) {
        pair.layout.mode = PngComparison::Beside;
        pair.split = split;
        request_render();
    }
    update();
}

void ImageViewerWindow::compose_comparison(PngComparison::Mode mode) {
    if (!comparison_ || comparison_->rebase || exporting_) return;
    auto &pair = *comparison_;
    pair.layout.mode = mode;
    controls_[compare_button_ + 7]->set_enabled(mode != PngComparison::Difference);
    pair.split = mode == PngComparison::Beside;
    pair.show_reference = pair.moving_divider = is_dragging_ = false;
    request_render();
    update();
}

void ImageViewerWindow::move_divider(int x) {
    auto &pair = *comparison_;
    const auto &bounds = pair.ready->bounds;
    if (bounds.width <= 0) return;
    int pos = std::clamp(x - canvas_rect_.x - bounds.x, 0, bounds.width);
    int split = int((int64_t(pos) * PngComparison::unit + bounds.width / 2) / bounds.width);
    if (pair.layout.split == split) return;
    pair.layout.split = split;
    request_render();
}

void ImageViewerWindow::cancel_export() {
    if (!exporting_) return;
    exporting_->proceed = {};
    exporting_->handoff.reset();
    // Serialize cancellation with just the atomic publication, never encoding or sync.
    pthread_mutex_lock(&worker_->mutex);
    if (!exporting_->retry && exporting_->outcome == Export::Preparing) exporting_->cancelled = true;
    pthread_mutex_unlock(&worker_->mutex);
    update();
}

namespace {
class ResizeOptions final : public ViewerWindow {
    const PngSize source_;
    PngSize result_{};
    bool width_last_{true};
    std::function<void(PngSize, bool, bool)> change_;
    std::shared_ptr<TextBox> width_box_ = std::make_shared<TextBox>();
    std::shared_ptr<TextBox> height_box_ = std::make_shared<TextBox>();
    std::shared_ptr<TextBox> scale_ = std::make_shared<TextBox>();
    std::shared_ptr<ViewCheckBox> lock_ = std::make_shared<ViewCheckBox>(tr("Lock current aspect ratio"), true);
    std::shared_ptr<ViewCheckBox> nearest_ = std::make_shared<ViewCheckBox>(tr("Pixel art (nearest) — off: photo (bilinear)"));
    std::shared_ptr<ViewLabel> preview_ = std::make_shared<ViewLabel>();
    std::shared_ptr<ViewButton> next_ = std::make_shared<ViewButton>(tr("Apply"));

    static int dimension(const std::string &text, int limit = PngSize::max_side) {
        int n = 0;
        for (char c : text) {
            if (c < '0' || c > '9') return 0;
            n = n * 10 + (c - '0');
            if (n > limit) return 0;
        }
        return n;
    }

    void refresh(bool from_width) {
        width_last_ = from_width;
        result_ = {dimension(width_box_->text()), dimension(height_box_->text())};
        if (lock_->is_checked()) {
            const int value = from_width ? result_.width : result_.height;
            const int base = from_width ? source_.width : source_.height;
            const int other = from_width ? source_.height : source_.width;
            int &linked = from_width ? result_.height : result_.width;
            linked = value ? std::max<int64_t>(1, (int64_t(value) * other + base / 2) / base) : 0;
            (from_width ? height_box_ : width_box_)->set_text(linked ? std::to_string(linked) : "");
        }
        const int percent = result_.valid() ? (100 * result_.width + source_.width / 2) / source_.width : 0;
        scale_->set_text(result_.valid() && percent && scaled(percent) == result_ ? std::to_string(percent) : "");
        validate();
    }

    void validate() {
        next_->set_enabled(result_.valid());
        preview_->set_text(result_.valid() ? tr("Document: ") + std::to_string(result_.width) + " × " +
                           std::to_string(result_.height) + " px" : tr("Use 1–16384 px per side, up to 16,777,216 pixels"));
        if (change_) change_(result_, nearest_->is_checked(), false);
        update();
    }

    PngSize scaled(int percent) const {
        if (!percent) return {};
        auto side = [percent](int n) { return std::max(1, int((int64_t(n) * percent + 50) / 100)); };
        return {side(source_.width), side(source_.height)};
    }

    void set_size(PngSize size) {
        result_ = size;
        width_box_->set_text(size.width ? std::to_string(size.width) : "");
        height_box_->set_text(size.height ? std::to_string(size.height) : "");
        validate();
    }

    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) close();
    }

public:
    ResizeOptions(PngSize source, bool nearest, std::function<void(PngSize, bool, bool)> change)
        : ViewerWindow(440, 300, tr("Resize image")), source_(source) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int w) {
            place_control(widget, x, y, w, 32);
        };
        place(std::make_shared<ViewLabel>(tr("Width (px)")), 16, 6, 128);
        place(std::make_shared<ViewLabel>(tr("Height (px)")), 156, 6, 128);
        place(std::make_shared<ViewLabel>(tr("Current (%)")), 296, 6, 128);
        place(width_box_, 16, 40, 128);
        place(height_box_, 156, 40, 128);
        place(scale_, 296, 40, 128);
        place(lock_, 16, 80, 408);
        place(nearest_, 16, 120, 408);
        place(preview_, 16, 166, 408);
        place(std::make_shared<ViewLabel>(tr("Live preview in the main window")), 16, 198, 408);
        nearest_->set_checked(nearest);
        auto original = std::make_shared<ViewButton>(tr("Current size"));
        auto cancel = std::make_shared<ViewButton>(tr("Cancel"));
        place(original, 16, 244, 140);
        place(cancel, 192, 244, 100);
        place(next_, 304, 244, 120);
        next_->set_accent(true);
        width_box_->on_text_changed.connect([this](const auto &) { refresh(true); });
        height_box_->on_text_changed.connect([this](const auto &) { refresh(false); });
        lock_->on_toggled.connect([this](bool) { refresh(width_last_); });
        nearest_->on_toggled.connect([this](bool) { validate(); });
        scale_->on_text_changed.connect([this](const auto &text) {
            set_size(scaled(dimension(text, 100 * PngSize::max_side)));
        });
        original->on_click.connect([this] { set_size(source_); scale_->set_text("100"); });
        cancel->on_click.connect([this] { close(); });
        next_->on_click.connect([this] {
            if (!result_.valid()) return;
            change_(result_, nearest_->is_checked(), true);
            close();
        });
        set_size(source);
        refresh(true);
        change_ = std::move(change);
        set_focused_widget(width_box_.get());
    }
};
} // namespace

ImageViewerWindow::Frame ImageViewerWindow::Preset::resolve(PngSize source) const {
    // Full-source sampling follows the input. Explicit crops keep absolute
    // coordinates; never clip or stretch a crop that falls outside the input.
    auto result = frame;
    if (frame.resize.source == SourceWindow::full(reference)) {
        result.resize.source = SourceWindow::full(source);
        if (frame.resize.size == reference) result.resize.size = source;
    }
    return result;
}

static Message orientation_name(Orientation t) {
    Message operations[] = {tr("No rotation"), tr("Transpose"), tr("Flip X"), tr("90° CW"),
                                tr("Flip Y"), tr("90° CCW"), "180°", tr("Transpose + flip X/Y")};
    return operations[t.transpose | (t.flip_x << 1) | (t.flip_y << 2)];
}

Message ImageViewerWindow::Preset::description() const {
    Message text = orientation_name(frame.transform);
    if (frame.cropped(reference)) text += tr(" · fixed crop");
    if (frame.resize == Frame::original(reference).resize) return text + tr(" · native scale");
    auto size = frame.resize.size.oriented(frame.transform);
    return text + tr(" · grid ") + std::to_string(size.width) + "×" + std::to_string(size.height) +
           (frame.resize.nearest ? tr(" · nearest") : tr(" · smooth"));
}

// The batch owns a separate decoder generation and publication lock. The main
// window can navigate or edit without changing the frozen selection or pixels.
// Allocate the transaction on the UI thread. Workers build all three targets
// before the final version audit; only the viewer owns the X11 selection.
struct ImageViewerWindow::FileCopy {
    X11Backend::FileOffer offer;
    X11Backend::FileFormats formats;
    std::set<std::tuple<unsigned long, unsigned long, unsigned long>> objects;
    Message problem;

    FileCopy() {
        static unsigned long sequence{};
        offer.transaction = (static_cast<unsigned long>(getpid()) << 32) | ++sequence;
        offer.cut = false;
    }

    int add(const Entry &entry) {
        const auto &v = entry.version;
        if (!v.filesystem) return EAGAIN;
        if (!objects.emplace(v.filesystem, v.inode, v.generation).second) {
            problem = tr("Duplicate file — select only one: ") + entry.path;
            return EEXIST;
        }
        offer.files.push_back({entry.path, v});
        return 0;
    }

    int encode() {
        formats = X11Backend::encode_files(offer);
        if (!formats.empty()) return 0;
        problem = tr("Unsupported path or clipboard limit exceeded. Select fewer files.");
        return E2BIG;
    }
};

bool ImageViewerWindow::publish_file_copy(const FileCopy &copy, const Message &message) {
    const auto transaction = copy.offer.transaction;
    auto lost = callbacks_.while_open([this, transaction] {
        if (notice_.offer != transaction || closing_) return;
        notice_ = tr("Clipboard changed · files no longer offered");
        update();
    });
    if (closing_ || !X11Backend::instance().copy_data(backend_handle(), copy.formats, lost)) return false;
    status_.clear();
    notice_ = message;
    notice_.offer = transaction;
    update();
    return true;
}

struct ImageViewerWindow::BatchWindow final : ViewerWindow {
    using Failure = BatchExportJournal::Failure;
    struct PagePlan : SheetPages {
        bool transfer(BatchExportJournal::Codec &io, std::shared_ptr<Files> &files, size_t pages, bool legacy) {
            uint32_t images = files ? files->size() : 0;
            uint8_t background = layout.background;
            if (!io.scalar(images) || !io.scalar(rows) || !io.scalar(layout.columns) ||
                !io.scalar(layout.cell) || !io.scalar(layout.gap) || !io.scalar(background) ||
                background > PngSheet::Black || count(images) != pages ||
                !io.text(pattern, 255) || !valid_pattern()) return false;
            layout.background = static_cast<PngSheet::Background>(background);
            if (io.reading) files = std::make_shared<Files>(images);
            if (legacy) {
                size_t index = SIZE_MAX;
                if (!io.scalar(index)) return false;
                if (index != SIZE_MAX) {
                    Preset cell;
                    if (index >= images || !cell.transfer(io) || !cell.frame.restorable(cell.reference)) return false;
                    (*files)[index].edit = SessionEdit::snapshot(cell.reference, cell.frame);
                }
            }
            for (auto &entry : *files)
                if (!Export::transfer_cell(io, entry, legacy) ||
                    io.bytes.size() > BatchExportJournal::maximum) return false;
            return true;
        }
    };
    const std::optional<PagePlan> requested_pages;
    std::optional<PagePlan> pages;
    // SPB3 stores the reference grid and its exact fixed-point edges, before
    // manual orientation. A resize in the viewer never forces a batch size.
    struct Recipe {
        PngSize reference;
        SourceWindow window;
        Orientation transform;

        bool transfer(BatchExportJournal::Codec &io) {
            uint8_t bits = transform.transpose | (transform.flip_x << 1) | (transform.flip_y << 2);
            if (!io.scalar(bits) || bits > 7 || !io.scalar(reference.width) || !io.scalar(reference.height) ||
                !io.scalar(window.left) || !io.scalar(window.top) || !io.scalar(window.right) ||
                !io.scalar(window.bottom) || !window.fits(reference)) return false;
            if (io.reading) transform = {bool(bits & 1), bool(bits & 2), bool(bits & 4)};
            return true;
        }

        PngRegion crop(PngSize image) const {
            // Round outwards to cover every intersecting pixel, including
            // subpixel crops on tiny images. Valid edges map into [0, side].
            auto edge = [](int64_t value, int from, int to, bool upper) {
                int64_t denominator = from * SourceWindow::unit;
                return int((value * to + (upper ? denominator - 1 : 0)) / denominator);
            };
            int x = edge(window.left, reference.width, image.width, false);
            int y = edge(window.top, reference.height, image.height, false);
            return {x, y, {edge(window.right, reference.width, image.width, true) - x,
                           edge(window.bottom, reference.height, image.height, true) - y}};
        }

        Message description() const {
            Message text = orientation_name(transform);
            if (window == SourceWindow::full(reference)) return text + tr(" · full image");
            auto percent = [](int64_t value, int side) {
                auto n = (value * 10000 + side * SourceWindow::unit / 2) / (side * SourceWindow::unit);
                return std::to_string(n / 100) + "." + std::to_string(100 + n % 100).substr(1) + "%";
            };
            return text + tr(" · source X ") + percent(window.left, reference.width) + "–" + percent(window.right, reference.width) +
                " · Y " + percent(window.top, reference.height) + "–" + percent(window.bottom, reference.height);
        }
    };
    std::optional<Recipe> recipe;
    const std::optional<Preset> requested;
    std::optional<Preset> preset;
    struct RetainedCopy {
        std::string path;
        file_version_t parent{}, previous{};
        ExportUndoJournal backup;
    };
    struct Row {
        enum State : uint8_t { Unpublished, Staged, Sync, Saved } state{};
        file_version_t directory{};
        std::optional<RetainedCopy> retained;
        enum Undo : uint8_t { Idle, Queued, Done } undo{};
        ExportUndoJournal backup;
        std::string restore_path;
        file_version_t restored{};
        Failure failure{};
        std::string path, temporary;
        Message result;
        file_version_t staged{};
        std::optional<file_version_t> previous;
        PngProof proof;
        PngSize source;
        // Exact cursor frame on the EXIF-normalized source, never a relative preset.
        std::optional<Frame> edit;
        bool ready{}, conflict{}, skipped{}, source_changed{};
        bool confirmed() const { return state == Saved && !undo && !skipped && !conflict; }
    };
    bool individual{};
    Frame output_frame(const Row &row, PngSize image) const {
        if (!image.valid()) return {};
        if (individual) return row.edit.value_or(Frame::original(image));
        if (preset) return preset->resolve(image);
        auto frame = Frame::original(image);
        auto crop = recipe ? recipe->crop(image) : PngRegion{0, 0, image};
        if (!crop.fits(image)) return {};
        if (recipe) frame.transform = recipe->transform;
        auto size = crop.size.fit_inside(longest);
        if (!(size == crop.size))
            frame.resize = {size, nearest, frame.resize.source.subset(crop, image)};
        else if (!(crop.size == image)) frame.crop = crop;
        return frame;
    }
    PngSize output_size(const Row &row, PngSize image) const {
        if (pages) return image;
        auto frame = output_frame(row, image);
        return frame.valid(image) ? frame.region().size : PngSize{};
    }
    const bool originals;
    BatchExportJournal journal;
    bool overwrite{};
    std::set<int> pending_consent;
    bool consent_selected{};
    std::string picked_folder;
    file_version_t picked_version{};
    std::shared_ptr<ViewButton> browse = std::make_shared<ViewButton>(tr("Browse…"));
    std::shared_ptr<ViewButton> relink = std::make_shared<ViewButton>(tr("Relink…"));
    using Match = SingleExportJournal::Match;
    std::string link_folder;
    file_version_t link_parent{};
    std::vector<std::pair<size_t, Match>> links;
    std::shared_ptr<ViewCheckBox> replace_files = std::make_shared<ViewCheckBox>(tr("Replace existing files (ask first)"));
    enum class Operation { Load, Forget, Plan, Begin, ExportRow, Open, Reveal, ReviewList, List, Copy, QueueUndo, UndoRow,
                           PlanRecovery, RecoverRow, FindLinks, ApplyLinks } operation = Operation::Load;
    // A separate, transient result list. Only the original rows may be checkpointed.
    std::vector<size_t> recovery_indices;
    std::vector<Row> recovered;
    std::string recovery_folder;
    file_version_t recovery_parent{};
    std::optional<ExportCapacity> recovery_space;
    std::shared_ptr<ViewButton> recover = std::make_shared<ViewButton>(tr("Recover selected…"));
    std::set<int> undo_selection;
    std::shared_ptr<ViewButton> history = std::make_shared<ViewButton>(tr("Next group"));
    std::shared_ptr<ViewButton> fresh = std::make_shared<ViewButton>(tr("New group"));
    std::shared_ptr<ViewButton> undo_marked = std::make_shared<ViewButton>(tr("Undo selected"));
    std::shared_ptr<ViewButton> undo_all = std::make_shared<ViewButton>(tr("Undo all"));
    std::shared_ptr<ViewButton> resume_undo = std::make_shared<ViewButton>(tr("Retry undo"));
    ImageViewerWindow &owner;
    std::shared_ptr<FilePicker> picker;
    std::shared_ptr<ListExport> results;
    std::shared_ptr<ViewDialog> list_mode = std::make_shared<ViewDialog>();
    std::shared_ptr<TransferWindow> manifest;
    bool manifest_busy{};
    void review_manifest(const std::shared_ptr<ListExport> &review);
    void finish_manifest(int error, const std::shared_ptr<ListExport> &job);
    std::unique_ptr<FileCopy> clipboard;
    std::set<int> selected_rows;
    bool recorded{}, blocked{}, confirm_forget{};
    int journal_error{};
    int initial_selection;
    int resolve = -1;
    Files choices;
    std::shared_ptr<Files> sources;
    std::vector<Row> rows;
    std::vector<Row> prior_rows;
    bool tight{};
    file_version_t binding(const Row &row) const {
        return row.directory.filesystem ? row.directory : parent;
    }
    std::string folder;
    Message estimate, log_estimate;
    std::shared_ptr<ViewLabel> capacity = std::make_shared<ViewLabel>();
    std::shared_ptr<ViewLabel> log_capacity = std::make_shared<ViewLabel>();
    std::shared_ptr<ViewButton> recheck = std::make_shared<ViewButton>(tr("Recheck space"));
    file_version_t parent{};
    int longest{};
    bool keep{}, nearest{}, running{}, started{}, preview{};
    size_t cursor{};
    std::shared_ptr<Export> active;
    std::shared_ptr<TextBox> destination = std::make_shared<TextBox>();
    std::shared_ptr<TextBox> limit = std::make_shared<TextBox>();
    std::shared_ptr<ViewCheckBox> copies = std::make_shared<ViewCheckBox>(tr("Keep both; off: skip conflicts"), true);
    std::shared_ptr<ViewCheckBox> edits = std::make_shared<ViewCheckBox>(tr("Current crop and orientation"));
    std::shared_ptr<ViewCheckBox> per_image = std::make_shared<ViewCheckBox>(tr("Use each image’s edits"));
    std::shared_ptr<ViewLabel> parameters = std::make_shared<ViewLabel>();
    std::shared_ptr<ViewCheckBox> pixels = std::make_shared<ViewCheckBox>(tr("Nearest (pixel art)"));
    std::shared_ptr<ViewList> list = std::make_shared<ViewList>();
    std::shared_ptr<ProgressBar> progress = std::make_shared<ProgressBar>();
    std::shared_ptr<ViewLabel> totals = std::make_shared<ViewLabel>();
    std::shared_ptr<ViewLabel> message = std::make_shared<ViewLabel>();
    std::shared_ptr<ViewButton> back = std::make_shared<ViewButton>(tr("Preview all"));
    std::shared_ptr<ViewButton> action = std::make_shared<ViewButton>(tr("Preview selected"));
    std::shared_ptr<ViewButton> cancel = std::make_shared<ViewButton>(tr("Close"));
    std::shared_ptr<ViewButton> forget = std::make_shared<ViewButton>(tr("Forget record"));
    std::shared_ptr<ViewButton> replace = std::make_shared<ViewButton>(tr("Use current source / new copy"));
    std::shared_ptr<ViewButton> open_results = std::make_shared<ViewButton>(tr("Open PNGs"));
    std::shared_ptr<ViewButton> copy_results = std::make_shared<ViewButton>(tr("Copy files"));
    std::shared_ptr<ViewButton> compare = std::make_shared<ViewButton>(tr("Compare"));
    std::shared_ptr<ViewButton> reveal = std::make_shared<ViewButton>(tr("Show in folder"));
    std::shared_ptr<ViewButton> save_paths = std::make_shared<ViewButton>(tr("Export NUL…"));
    std::shared_ptr<ViewButton> retry = std::make_shared<ViewButton>(tr("Retry selected"));
    std::unique_ptr<Worker> worker = std::make_unique<Worker>();

    BatchWindow(ImageViewerWindow &viewer, Files files, const std::string &initial, int selected,
                std::optional<Preset> chosen, bool copy_originals, std::optional<PagePlan> plan = {})
        : ViewerWindow(704, plan ? 566 : 606, plan ? tr("Contact sheet pages") : copy_originals ? tr("Copy originals") : tr("Batch PNG")),
          requested_pages(plan), pages(plan), requested(chosen), preset(chosen),
          originals(copy_originals), journal(originals, bool(pages)),
          owner(viewer), initial_selection(selected), choices(std::move(files)) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int w, int h = 32) {
            place_control(widget, x, y, w, h);
        };
        place(std::make_shared<ViewLabel>(tr("Output folder")), 14, 10, 126);
        place(destination, 144, 10, 324);
        place(relink, 474, 10, 102);
        relink->on_click.connect([this] { choose_links(); });
        place(browse, 582, 10, 108);
        browse->on_click.connect([this] {
            if (active || blocked || preview || (picker && picker->is_visible())) return;
            picker = std::make_shared<ViewPicker>(started ? tr("Redirect unfinished exports") : tr("Choose output folder"),
                                                  false, started ? "/" : destination->text(), this);
            picker->choose_directory().connect([this](const std::string &path, file_version_t version) {
                if (active || blocked || preview) return;
                picked_folder = path;
                picked_version = version;
                destination->set_text(path);
                if (started) {
                    for (auto &row : rows) row.directory = binding(row);
                    prior_rows = rows;
                    folder = path;
                    parent = version;
                    prepare(false);
                }
            });
            picker->show();
        });
        destination->set_text(initial);
        if (pages) {
            place(std::make_shared<ViewLabel>(tr("Name pattern ({page} = 0001)")), 14, 48, 258);
            place(limit, 278, 48, 412);
            limit->set_text(pages->pattern);
        } else if (originals) {
            open_results->set_text(tr("Open copies"));
            place(std::make_shared<ViewLabel>(tr("JPEG, PNG, BMP · original names, extensions and embedded metadata")), 14, 48, 676);
            place(replace_files, 324, 84, 366);
            copies->set_text(tr("Keep both; neither: skip"));
        } else {
            place(std::make_shared<ViewLabel>(tr("Max edge (px, blank = original)")), 14, 48, 258);
            place(limit, 278, 48, 108);
            place(pixels, 398, 48, 174);
            replace_files->set_text(tr("Replace"));
            place(replace_files, 576, 48, 114);
            copies->set_text(tr("Keep both"));
            place(edits, 220, 84, 240);
            place(per_image, 464, 84, 226);
            per_image->on_toggled.connect([this](bool on) {
                if (!active && !started && !preview) {
                    if (on) edits->set_checked(false);
                    controls();
                    describe_mode();
                }
            });
        }
        place(copies, 14, 84, originals || pages ? 306 : 202);
        copies->on_toggled.connect([this](bool on) { if (on) replace_files->set_checked(false); });
        replace_files->on_toggled.connect([this](bool on) { if (on) copies->set_checked(false); });
        place(parameters, 14, 116, 676, 26);
        place(list, 14, 146, 676, 142);
        edits->on_toggled.connect([this](bool) { if (!active && !started && !preview) describe_mode(); });
        place(capacity, 14, 290, 676, 26);
        place(log_capacity, 14, 316, 676, 26);
        place(recheck, 208, 472, 148);
        recheck->on_click.connect([this] {
            if (active) return;
            if (!recovered.empty()) return plan_recovery();
            if (blocked) return load_record();
            preview = false;
            prepare(false, true);
        });
        if (!pages && !originals) {
            place(open_results, 14, 350, 122);
            place(compare, 142, 350, 108);
            place(reveal, 256, 350, 140);
            place(save_paths, 402, 350, 138);
            place(retry, 546, 350, 144);
            compare->on_click.connect([this] { compare_results(); });
        } else {
            place(open_results, 14, 350, 152);
            place(reveal, 176, 350, 168);
            place(save_paths, 354, 350, 158);
            place(retry, 522, 350, 168);
        }
        open_results->on_click.connect([this] { select_results(Operation::Open); });
        reveal->on_click.connect([this] { select_results(Operation::Reveal); });
        save_paths->on_click.connect([this] { select_results(Operation::List); });
        retry->on_click.connect([this] {
            if (active) return;
            if (recovered.empty()) return begin(true);
            for (int index : list->selected_indices()) if (size_t(index) < recovered.size()) {
                auto &item = recovered[index];
                if (item.state == Row::Unpublished) item.skipped = !item.skipped;
            }
            recovery_report();
        });
        place(progress, 14, 392, 676, 22);
        place(totals, 14, 416, 676, 26);
        place(message, 14, 442, 676, 26);
        place(back, 14, 472, 190);
        place(action, 360, 472, 198);
        place(cancel, 570, 472, 120);
        place(forget, 14, 516, 190);
        place(copy_results, 210, 516, 132);
        copy_results->on_click.connect([this] { select_results(Operation::Copy); });
        place(replace, 348, 516, pages ? 342 : 154);
        if (!pages) {
            place(recover, 508, 516, 182);
            recover->on_click.connect([this] { choose_recovery(); });
            place(history, 14, 558, 126);
            place(fresh, 146, 558, 122);
            place(undo_marked, 274, 558, 160);
            place(undo_all, 440, 558, 116);
            place(resume_undo, 562, 558, 128);
            history->on_click.connect([this] { switch_group(false); });
            fresh->on_click.connect([this] { switch_group(true); });
            undo_marked->on_click.connect([this] { queue_undo(true); });
            undo_all->on_click.connect([this] { queue_undo(false); });
            resume_undo->on_click.connect([this] {
                if (active || blocked || (picker && picker->is_visible())) return;
                selected_rows.clear();
                cursor = 0;
                advance_undo();
            });
        }
        forget->on_click.connect([this] {
            if (active || !recorded) return;
            if (!confirm_forget) {
                controls();
                confirm_forget = true;
                forget->set_text(tr("Confirm forget"));
                return message->set_text(tr("Delete this history and its backups? Output files stay on disk."));
            }
            operation = Operation::Forget;
            auto job = std::make_shared<Export>();
            job->batch_step = [this](Worker &, Export &task) { return forget_group(task); };
            submit(job);
        });
        replace->on_click.connect([this] {
            if (active || !started) return;
            int index = list->selected();
            if (index < 0 || size_t(index) >= rows.size() || !rows[index].conflict)
                return message->set_text(tr("Select a changed source or output first."));
            if (rows[index].backup.phase || rows[index].undo || rows[index].state != Row::Unpublished)
                return message->set_text(tr("Use New group to preserve this history and its backup."));
            if (individual && rows[index].source_changed)
                return message->set_text(tr("Restore the original source or start a new batch for the changed image."));
            resolve = index;
            preview = false;
            prepare(false);
        });
        action->set_accent(true);
        back->on_click.connect([this] {
            if (active) return;
            if (!links.empty()) {
                links.clear();
                return report(false);
            }
            if (!recovered.empty()) {
                recovered.clear();
                recovery_indices.clear();
                recovery_space.reset();
                destination->set_text(folder);
                return report(false);
            }
            if (started) {
                if (preview) {
                    if (!prior_rows.empty()) return load_record();
                    preview = false;
                    controls();
                    message->set_text(tr("Adjust conflict handling, then preview unfinished items again."));
                }
                return;
            }
            if (preview) select_sources(0); else prepare(true);
        });
        action->on_click.connect([this] {
            if (active) return;
            if (!links.empty()) return check_links(true);
            if (!recovered.empty()) {
                cursor = 0;
                return advance_recovery();
            }
            if (!preview) return prepare(false);
            begin(false);
        });
        cancel->on_click.connect([this] { close(); });
        add_child(list_mode);
        set_close_guard([this] {
            if (picker && picker->is_visible()) return false;
            if (list_mode->is_visible()) { list_mode->dismiss(); return false; }
            if (!active && manifest_busy) return false;
            if (!active) return true;
            interrupt();
            message->set_text(tr("Cancelling…"));
            return false;
        });
        on_close.connect([this] { shutdown(); });
        select_sources(selected);
        if (worker->started) {
            Application::instance()->watch_fd(worker->fd, callbacks_.while_open([this] { receive(); }));
            load_record();
        }
        else {
            message->set_text(tr("Cannot start export worker"));
            action->set_enabled(false);
            back->set_enabled(false);
            forget->set_enabled(false);
            replace->set_enabled(false);
        }
    }

    ~BatchWindow() override { shutdown(); }
    void switch_group(bool vacant) {
        if (active || (picker && picker->is_visible())) return;
        if (int error = journal.select(vacant))
            return message->set_text(error == ENOENT ? tr("No other saved groups.") : error == ENOSPC ?
                tr("History full. Forget a group to free a slot.") : viewer_error(error));
        started = recorded = false;
        list->set_entries({});
        load_record();
    }
    void load_record() {
        prior_rows.clear();
        if (!pages) set_title((originals ? tr("Copy originals") : tr("Batch PNG")) +
                              " · " + tr("Group ") + std::to_string(journal.index() + 1));
        message->set_text(tr("Looking for a saved batch…"));
        operation = Operation::Load;
        blocked = running = preview = false;
        journal_error = 0;
        auto job = std::make_shared<Export>();
        job->batch_step = [this](Worker &, Export &task) {
            std::string bytes;
            rows.clear();
            if (int error = journal.load(bytes)) return error;
            if (bytes.empty()) return 0;
            if (!transfer(bytes, true)) return EINVAL;
            uint32_t index{};
            auto failure = journal.last_failure(index);
            if (failure != Failure::Clear && index < rows.size()) rows[index].failure = failure;
            for (size_t i = 0; i < rows.size(); ++i) {
                if (task.cancelled) return ECANCELED;
                auto &row = rows[i];
                if (!row.undo && row.state != Row::Unpublished) verify(row, task);
                audit_source(i);
                row.ready = false;
            }
            return 0;
        };
        submit(job);
    }
    void shutdown() {
        if (!worker) return;
        if (worker->started && Application::instance()) Application::instance()->unwatch_fd(worker->fd);
        if (active) interrupt();
        worker.reset();
        journal.release();
    }
    void interrupt() {
        pthread_mutex_lock(&worker->mutex);
        active->cancelled = true;
        ++worker->generation;
        pthread_mutex_unlock(&worker->mutex);
    }
    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) close();
    }
    void controls() {
        undo_selection.clear();
        bool idle = worker->started && !active;
        history->set_enabled(idle);
        fresh->set_enabled(idle && (recorded || blocked));
        bool review = idle && recorded && !blocked && !preview;
        relink->set_enabled(review && recovered.empty() && std::any_of(rows.begin(), rows.end(), [](const Row &r) {
            return r.state == Row::Saved && !r.undo;
        }));
        recover->set_enabled(review && prior_rows.empty() && std::any_of(rows.begin(), rows.end(), [](const Row &row) {
            return row.previous || row.retained;
        }));
        undo_marked->set_enabled(review);
        undo_all->set_enabled(review);
        resume_undo->set_enabled(review && has_queued());
        undo_marked->set_text(tr("Undo selected"));
        undo_all->set_text(tr("Undo all"));
        pending_consent.clear();
        retry->set_text(prior_rows.empty() ? tr("Retry selected") : tr("Apply & retry"));
        recheck->set_enabled(worker->started && !active && (blocked || started || preview));
        recheck->set_text(blocked ? tr("Reload record") : tr("Recheck space"));
        confirm_forget = false;
        forget->set_text(tr("Forget record"));
        forget->set_enabled(!active && recorded && !blocked && prior_rows.empty());
        replace->set_enabled(!active && started && !blocked && prior_rows.empty());
        for (auto button : {open_results, reveal, save_paths}) button->set_enabled(!active && started && !blocked);
        copy_results->set_enabled(idle && started && !blocked && std::any_of(rows.begin(), rows.end(),
            [](const Row &row) { return row.confirmed(); }));
        compare->set_enabled(idle && started && !blocked && std::any_of(rows.begin(), rows.end(), [](const Row &row) {
            return row.state == Row::Saved && !row.undo;
        }));
        retry->set_enabled(!active && started && preview && !blocked);
        list->set_enabled(!active);
        const bool editable = !active && !preview && !blocked;
        destination->set_enabled(editable && !started);
        browse->set_enabled(editable);
        browse->set_text(started ? tr("Redirect…") : tr("Browse…"));
        replace_files->set_enabled(editable);
        const bool options = editable && !started && !preset;
        per_image->set_enabled(options);
        limit->set_enabled(options && !per_image->is_checked());
        pixels->set_enabled(options && !per_image->is_checked());
        edits->set_enabled(options && !per_image->is_checked());
        replace->set_text(pages ? tr("New copy for changed output") : tr("Resolve as copy"));
        copies->set_enabled(editable);
        cancel->set_text(active ? tr("Cancel") : tr("Close"));
        back->set_enabled(!active && !blocked && (preview || (!started && !pages)));
        back->set_text(!prior_rows.empty() ? tr("Discard redirect") : started ? tr("Change policy") : pages ? tr("Change options") : preview ? tr("Change selection") : tr("Preview all"));
        action->set_enabled(!active && !blocked && (!pages || started || !choices.empty()));
        action->set_text(preview ? (!prior_rows.empty() ? tr("Apply & resume") : started ? tr("Resume all ready") : originals ? tr("Copy originals") : tr("Export PNG")) :
                         started ? tr("Verify batch") : pages ? tr("Preview pages") : tr("Preview selected"));
        if (!active && !links.empty()) {
            for (auto button : {history, fresh, undo_marked, undo_all, resume_undo, recover, forget, replace,
                                save_paths, copy_results, compare, browse, relink, open_results, reveal, retry, recheck})
                button->set_enabled(false);
            copies->set_enabled(false);
            replace_files->set_enabled(false);
            back->set_enabled(true);
            back->set_text(tr("Discard mapping"));
            action->set_text(tr("Relink verified"));
            action->set_enabled(std::any_of(links.begin(), links.end(), [](auto link) { return link.second == Match::Verified; }));
        }
        if (!recovered.empty()) {
            for (auto button : {history, fresh, undo_marked, undo_all, resume_undo, recover, forget, replace,
                                save_paths, copy_results, compare, browse}) button->set_enabled(false);
            copies->set_enabled(false);
            replace_files->set_enabled(false);
            back->set_enabled(idle);
            back->set_text(tr("Back to history"));
            retry->set_enabled(idle);
            retry->set_text(tr("Skip / include"));
            recheck->set_text(tr("Recheck"));
            action->set_text(tr("Recover pending"));
            action->set_enabled(idle && recovery_space && std::any_of(recovered.begin(), recovered.end(),
                [](const Row &item) { return item.ready && !item.skipped; }));
            bool saved = idle && std::any_of(recovered.begin(), recovered.end(), [](const Row &r) { return r.confirmed(); });
            open_results->set_enabled(saved);
            reveal->set_enabled(saved);
            save_paths->set_enabled(saved);
        }
        if (manifest_busy) {
            for (auto button : {history, fresh, undo_marked, undo_all, resume_undo, recover, forget, replace,
                                save_paths, copy_results, compare, browse, relink, open_results, reveal, retry, recheck,
                                back, action}) button->set_enabled(false);
            copies->set_enabled(false);
            replace_files->set_enabled(false);
            list->set_enabled(false);
        }
        update();
    }
    void describe_mode() {
        if (pages) {
            size_t n = started || preview ? sources->size() : choices.size();
            return parameters->set_text(std::to_string(n) + tr(" images · ") + std::to_string(pages->count(n)) +
                tr(" pages · ") + std::to_string(pages->layout.columns) + tr(" columns × ") + std::to_string(pages->rows) + tr(" rows/page"));
        }
        if (originals) return parameters->set_text(tr("Byte-for-byte from disk · unsaved edits and view transforms are excluded."));
        if (preset) return parameters->set_text(tr("Preset · ") + preset->description());
        if (per_image->is_checked()) return parameters->set_text(tr("Exact crop, orientation and resize per image"));
        parameters->set_text(edits->is_checked() ? tr("Current crop, rotation and flips for all images") :
                                                  tr("Disk originals · no manual crop, rotation or flips"));
    }
    void select_sources(int selected) {
        preview = false;
        describe_mode();
        capacity->set_text("");
        log_capacity->set_text("");
        totals->set_text("");
        std::vector<ViewEntry> items;
        for (auto &file : choices) items.push_back({file.path, {}, {}});
        list->set_multiple(!pages);
        list->set_entries(std::move(items));
        list->set_selected(pages ? -1 : selected);
        message->set_text(pages ? tr("All listed images will be included in order. Choose a folder and preview pages.") :
                          originals ? tr("Ctrl / Shift to select disk originals. Preview before copying.") :
                          preset ? tr("Ctrl / Shift to select. Images outside the crop bounds will be skipped.") :
                                   tr("Ctrl / Shift to select. Per-image mode uses original pixels for unedited images."));
        controls();
    }
    void submit(std::shared_ptr<Export> job) {
        active = std::move(job);
        active->generation = worker->generation.load();
        active->cancelled = false;
        pthread_mutex_lock(&worker->mutex);
        worker->pending_export = active;
        pthread_cond_signal(&worker->wake);
        pthread_mutex_unlock(&worker->mutex);
        controls();
    }
    void begin(bool selected_only) {
        if (active || !preview || blocked) return;
        std::set<int> replacements;
        for (size_t i = 0; i < rows.size(); ++i)
            if (rows[i].ready && rows[i].previous && rows[i].state != Row::Sync &&
                (!selected_only || list->selected_indices().count(i))) replacements.insert(i);
        if (!replacements.empty() && (replacements != pending_consent || consent_selected != selected_only)) {
            controls();
            pending_consent = replacements;
            consent_selected = selected_only;
            (selected_only ? retry : action)->set_text(tr("Confirm replace"));
            return message->set_text(tr("Back up and replace ") + std::to_string(replacements.size()) +
                                     tr(" marked files? Click again to confirm."));
        }
        if (std::none_of(rows.begin(), rows.end(), [](const Row &row) { return row.ready; }))
            return message->set_text(tr("No pending work. Change policy to verify again."));
        if (selected_only) {
            const auto &marks = list->selected_indices();
            if (std::none_of(marks.begin(), marks.end(), [this](int i) { return rows[i].ready; }))
                return message->set_text(tr("Select ready or sync-pending rows in the verified preview."));
            for (size_t i = 0; i < rows.size(); ++i) {
                if (!rows[i].ready || marks.count(i)) continue;
                rows[i].ready = false;
                if (rows[i].state != Row::Sync) rows[i].result = tr("Deferred");
            }
        }
        preview = false;
        totals->set_text("");
        cursor = 0;
        operation = Operation::Begin;
        auto job = std::make_shared<Export>();
        job->batch_step = [this](Worker &, Export &task) {
            if (task.cancelled) return ECANCELED;
            if (!prior_rows.empty()) {
                Snapshot current;
                File dir(folder, O_DIRECTORY | O_NOFOLLOW);
                if (!current.capture(dir.fd) || !current.matches_token(parent)) return EAGAIN;
                for (size_t i = 0; i < prior_rows.size(); ++i) {
                    auto &old = prior_rows[i];
                    if (old.state == Row::Staged && rows[i].state == Row::Unpublished &&
                        (!verify(old, task) || old.state != Row::Staged)) return EAGAIN;
                }
            }
            if (int error = checkpoint(&task.checkpoint_unchanged)) return error;
            journal.note(0, Failure::Clear);
            // Only now may a superseded private stage be retired. Its final
            // name and any replacement payload are never cleanup targets.
            for (size_t i = 0; i < prior_rows.size() && !task.cancelled; ++i) {
                auto &old = prior_rows[i];
                if (old.state != Row::Staged || rows[i].state != Row::Unpublished ||
                    !SingleExportJournal::stage_name(old.temporary)) continue;
                auto epoch = szpont_tree_epoch();
                Snapshot dir;
                if (verify(old, task) && old.state == Row::Staged && journal.current() &&
                    dir.lookup(parent_path(old.path), true) && dir.matches_token(old.directory) &&
                    !szpont_publish_sibling(old.temporary.c_str(), nullptr, &old.staged, nullptr, &dir.version, epoch))
                    sync_parent_directory(old.temporary);
            }
            return 0;
        };
        submit(job);
    }

    // The rename preserves the stage token. Only a completed directory
    // barrier (Saved) makes the verified name eligible for handoff.
    bool verify(Row &row, Export &task, Snapshot *pin = nullptr) {
        Export evidence;
        restore(row, evidence);
        auto reject = [&](Message reason) {
            if (!task.cancelled) {
                row.conflict = true;
                row.ready = false;
                row.result = reason;
            }
            return false;
        };
        if (task.cancelled || evidence.reconcile(0, true)) return reject(tr("Output missing, replaced or unavailable"));
        const bool published = evidence.outcome == Export::Published;
        File png(published ? row.path : row.temporary, O_NOFOLLOW);
        if (!published) evidence.outcome = Export::Unknown;
        Snapshot checked;
        int error = row.source.valid() ? row.proof.verify_png(png.fd, task.cancelled, output_size(row, row.source)) :
                                         row.proof.verify(png.fd, task.cancelled);
        if (error || !checked.capture(png.fd) ||
            !checked.matches_token(row.staged) || checked.version.changes != row.staged.changes ||
            evidence.reconcile(0, true) || published != (evidence.outcome == Export::Published))
            return reject(tr("Output changed or unreadable"));
        row.conflict = false;
        if (!published) {
            row.result = tr("Staged; not published");
            return true;
        }
        if (row.state != Row::Saved) row.state = Row::Sync;
        row.ready = row.state == Row::Sync;
        row.result = row.ready ? tr("Published; sync pending") : tr("Saved · verified");
        if (pin) *pin = checked;
        return true;
    }

    void compare_results() try {
        if (active || !started || blocked || pages || originals || (picker && picker->is_visible())) return;
        if (owner.refresh_blocked() || !owner.worker_available() || owner.pending_sync_ || owner.profile_busy_ ||
            owner.previewing_ || owner.receiving_files_ || owner.navigation_pending_)
            return message->set_text(tr("Finish the current viewer operation before comparing."));
        auto review = std::make_unique<Comparison>();
        const auto &selected = list->selected_indices();
        bool matched = selected.empty();
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto &row = rows[i];
            if (row.state != Row::Saved || row.undo) continue;
            const bool marked = selected.count(i);
            matched |= marked;
            if (selected.size() > 1 && !marked) continue;
            if (selected.size() == 1 && marked) review->position = review->exports.size();
            auto pair = std::make_shared<ExportPair>();
            pair->files = {(*sources)[i], {{row.path, row.staged, binding(row)}, {}}};
            pair->proof = row.proof;
            pair->source = row.source;
            pair->output = output_size(row, row.source);
            review->exports.push_back(std::move(pair));
        }
        if (review->exports.empty() || !matched)
            return message->set_text(tr("Select confirmed PNGs to compare."));
        owner.stop_slides();
        owner.show_comparison(std::move(review));
    } catch (const std::bad_alloc &) {
        owner.end_comparison();
        message->set_text(tr("Not enough memory for comparison."));
    }

    std::vector<Row> &result_rows() { return recovered.empty() ? rows : recovered; }
    void select_results(Operation op) try {
        if (active || !started || blocked || (picker && picker->is_visible())) return;
        selected_rows.clear();
        for (int i : list->selected_indices()) {
            if (size_t(i) < result_rows().size() && result_rows()[i].confirmed()) selected_rows.insert(i);
            else if (op == Operation::Copy) return message->set_text(tr("Select only confirmed outputs. Clipboard unchanged."));
        }
        if (selected_rows.empty()) return message->set_text(tr("Ctrl/Shift to select confirmed files. Verify batch to refresh."));
        operation = op;
        results = std::make_shared<ListExport>();
        if (op == Operation::Copy) clipboard = std::make_unique<FileCopy>();
        if (op != Operation::List) return run_results();
        operation = Operation::ReviewList;
        list_mode->arrange({0, 0, width(), height()});
        list_mode->present(tr("NUL path list"), tr("Portable lists use paths relative to a folder you choose.\nAbsolute lists use the original paths."),
            tr("Choose base…"), [this] {
                auto initial = parent_path(result_rows()[*selected_rows.begin()].path);
                picker = std::make_shared<ViewPicker>(tr("Choose collection base folder"), false, initial, this);
                picker->choose_directory().connect([this](const std::string &path, file_version_t token) {
                    results->base = std::make_shared<PortableCollection>();
                    if (!results->base->pin(path, &token)) return message->set_text(tr(PortableCollection::changed));
                    run_results();
                });
                picker->on_close.connect([this] { manifest_busy = false; controls(); });
                picker->show();
                manifest_busy = true;
                controls();
            }, tr("Absolute paths"), [this] { run_results(); });
    } catch (const std::bad_alloc &) { controls(); message->set_text(tr("Not enough memory for selection")); }

    void run_results() {
        auto job = std::make_shared<Export>();
        job->batch_step = [this](Worker &engine, Export &task) {
            results->ticket = task.generation;
            if (operation == Operation::ReviewList || operation == Operation::List) {
                if (!journal.current()) return EAGAIN;
                // Verify copies: a failed handoff must not rewrite the batch or recovery plan.
                size_t pos = 0;
                for (int index : selected_rows) {
                    if (task.cancelled) return ECANCELED;
                    size_t i = pos++;
                    if (operation == Operation::List && !results->include[i]) continue;
                    auto row = result_rows()[index];
                    Snapshot pin;
                    bool valid = row.confirmed() && verify(row, task, &pin) && S_ISREG(pin.info.st_mode);
                    if (task.cancelled) return ECANCELED;
                    if (operation == Operation::List) {
                        if (!valid || !results->files[i].pinned.matches(pin)) return EAGAIN;
                    } else {
                        results->files.push_back({{row.path, row.staged, binding(row)}, pin});
                        results->include.push_back(valid);
                    }
                }
                if (task.cancelled) return ECANCELED;
                if (operation == Operation::ReviewList) {
                    if (int error = results->inspect(engine.generation)) return error;
                    for (size_t i = 0; i < results->states.size(); ++i)
                        if (!results->include[i] && results->states[i] == Entry::Valid) results->states[i] = Entry::Changed;
                    return journal.current() ? 0 : EAGAIN;
                }
                // Protect all reserved output and original names in the writer's final epoch check.
                for (const auto *group : {&rows, &recovered, &prior_rows})
                    for (const auto &row : *group) if (!row.path.empty())
                        results->files.push_back({{row.path, row.staged, binding(row)}, {}});
                results->files.insert(results->files.end(), sources->begin(), sources->end());
                results->include.resize(results->files.size(), false);
                if (!journal.current()) return EAGAIN;
                return results->save(engine.generation);
            }
            for (int index : selected_rows) {
                auto &row = result_rows()[index];
                Snapshot pin;
                if (task.cancelled) return ECANCELED;
                if (!row.confirmed() || !verify(row, task, &pin)) return task.cancelled ? ECANCELED : EAGAIN;
                results->files.push_back({{row.path, row.staged, binding(row)}, pin});
                if (operation == Operation::Copy) {
                    auto &output = results->files.back();
                    if (!absolute(output.path)) return EINVAL;
                    if (int error = clipboard->add(output)) return error;
                }
            }
            auto cancelled = [&] { return task.cancelled || engine.generation != task.generation; };
            Handoff::Input input;
            if (operation == Operation::Reveal) {
                if (int error = input.prepare(results->files, cancelled)) return error;
            } else if (operation == Operation::Copy) {
                if (int error = clipboard->encode()) return error;
                if (!journal.current()) return EAGAIN;
            }
            size_t position = 0;
            for (int index : selected_rows) {
                if (cancelled()) return ECANCELED;
                const auto &entry = results->files[position++];
                Snapshot named;
                if (entry.audit(named) != Entry::Valid) {
                    result_rows()[index].conflict = true;
                    result_rows()[index].result = tr("Output changed during verification");
                    return EAGAIN;
                }
            }
            if (cancelled()) return ECANCELED;
            return operation == Operation::Reveal ? Handoff::run(input, {}, nullptr, cancelled) : 0;
        };
        message->set_text(tr("Checking selected file versions and checksums…"));
        submit(job);
    }

    void finish_results(int error) try {
        auto verified = std::move(results);
        auto copy = std::move(clipboard);
        controls();
        if (operation == Operation::ReviewList || operation == Operation::List) return finish_manifest(error, verified);
        if (error) {
            if (recovered.empty()) report(false); else recovery_report();
            if (copy && !copy->problem.empty()) return message->set_text(copy->problem);
            if (operation == Operation::Reveal && error != EAGAIN) return message->set_text(Handoff::diagnosis(error));
            return message->set_text(error == EAGAIN ? tr("File or destination changed. Verify batch and select again.") :
                error == E2BIG ? tr("Selection too large; select fewer files.") : viewer_error(error));
        }
        if (operation == Operation::Copy) {
            auto text = tr("Copied output files: ") + std::to_string(selected_rows.size()) + tr(" · Paste in Szponter");
            if (!owner.publish_file_copy(*copy, text)) return message->set_text(tr("Cannot take ownership of the X11 clipboard."));
            return message->set_text(text);
        }
        if (operation == Operation::Open) {
            auto &windows = owner.result_windows_;
            windows.erase(std::remove_if(windows.begin(), windows.end(), [](const auto &w) { return !w->is_visible(); }), windows.end());
            auto viewer = std::make_shared<ImageViewerWindow>();
            windows.push_back(viewer);
            viewer->show();
            auto files = std::make_shared<Files>(std::move(verified->files));
            if (!viewer->start_open(files->front().path, files, 0, OpenMode::Next, files->size()))
                return message->set_text(tr("Cannot open the result collection"));
        }
        message->set_text(std::to_string(selected_rows.size()) + (operation == Operation::Open ? tr(" images opened in a new collection") :
            tr(" images sent to Szponter")));
    } catch (const std::bad_alloc &) { message->set_text(tr("Not enough memory for the result collection")); }
    static std::string image_extension(const std::string &path) {
        auto dot = path.rfind('.');
        if (dot == std::string::npos || dot < path.rfind('/') + 1) return {};
        auto ext = path.substr(dot), folded = ext;
        std::transform(folded.begin(), folded.end(), folded.begin(), [](unsigned char c) { return std::tolower(c); });
        for (auto candidate : image_extensions) if (folded == candidate) return ext;
        return {};
    }
    bool transfer(std::string &bytes, bool reading, std::vector<Row> *replacement = nullptr, bool move_route = false) {
        auto &rows = replacement ? *replacement : this->rows;
        auto &route = move_route ? link_folder : folder;
        auto &route_parent = move_route ? link_parent : parent;
        BatchExportJournal::Codec io{bytes, reading};
        constexpr uint32_t spb1 = 0x31425053, spb2 = 0x32425053, spb3 = 0x33425053;
        constexpr uint32_t spb4 = 0x34425053; // Full preset, independent of the account catalog.
        constexpr uint32_t spb5 = 0x35425053; // Per-row exact frame or identity, no global scaling.
        constexpr uint32_t spc1 = 0x31435053; // Disk copies, no pixel recipe.
        constexpr auto spp1 = BatchExportJournal::legacy_pages, spp2 = BatchExportJournal::pages_format;
        uint32_t magic = pages ? spp2 : originals ? spc1 : individual ? spb5 : preset ? spb4 : spb3, count = rows.size();
        uint8_t flags = keep | ((originals ? overwrite : nearest) << 1) | (recipe.has_value() << 2);
        magic |= BatchExportJournal::routed;
        if (!pages && !originals && (overwrite || std::any_of(rows.begin(), rows.end(), [](const Row &r) {
            return r.previous || r.retained;
        }))) magic |= BatchExportJournal::replacements;
        if (!io.scalar(magic)) return false;
        bool routed = magic & BatchExportJournal::routed;
        bool png_replacements = magic & BatchExportJournal::replacements;
        magic &= ~(BatchExportJournal::routed | BatchExportJournal::replacements);
        if (png_replacements && (!routed || pages || originals)) return false;
        if ((pages ? magic != spp1 && magic != spp2 : originals ? magic != spc1 :
            magic != spb1 && magic != spb2 && magic != spb3 && magic != spb4 && magic != spb5) ||
            !io.scalar(count) || !count || count > 4096 ||
            !io.scalar(flags) || flags > (magic == spb3 ? 7 : 3) || !io.scalar(longest) || longest < 0 || longest > PngSize::max_side ||
            !io.path(route) || route.empty() || !io.token(route_parent) || !route_parent.filesystem) return false;
        if (originals && (longest || flags == 3)) return false;
        if (magic == spb5 && (longest || flags > 1)) return false;
        if (pages && (longest || flags > 1 || !pages->transfer(io, sources, count, magic == spp1))) return false;
        if (reading) {
            individual = magic == spb5;
            preset.reset();
            if (magic == spb4) preset.emplace();
            recipe.reset();
            if (flags & 4) recipe.emplace();
            keep = flags & 1;
            nearest = !originals && (flags & 2);
            overwrite = originals && (flags & 2);
            if (!pages) sources = std::make_shared<Files>(count);
            rows.resize(count);
        }
        if (png_replacements) {
            uint8_t replace_policy = overwrite;
            if (!io.scalar(replace_policy) || replace_policy > 1 || (replace_policy && keep)) return false;
            overwrite = replace_policy;
        }
        if (preset && (longest || !preset->transfer(io) || nearest != preset->frame.resize.nearest)) return false;
        if (recipe && !recipe->transfer(io)) return false;
        std::set<std::string> names;
        if (pages && reading) for (const auto &entry : *sources) names.insert(entry.path);
        for (size_t i = 0; i < count; ++i) {
            auto &entry = (*sources)[i];
            auto &st = entry.pinned.info;
            auto &row = rows[i];
            auto directory = binding(row);
            if (routed && (!io.token(directory) || !directory.filesystem)) return false;
            if (reading) row.directory = directory;
            if (routed && (originals || png_replacements)) {
                uint8_t retained = row.retained.has_value();
                if (!io.scalar(retained) || retained > 1) return false;
                if (retained) {
                    if (reading) row.retained.emplace();
                    auto &old = *row.retained;
                    if (!io.path(old.path) || old.path.empty() || !io.token(old.parent) || !old.parent.filesystem ||
                        !io.token(old.previous) || !old.previous.filesystem || !old.backup.transfer(io) ||
                        old.backup.phase > ExportUndoJournal::Prepared) return false;
                }
            }
            if (!pages && (!io.path(entry.path, 4095) || entry.path.empty() || !io.token(entry.version) || !io.token(entry.parent) ||
                !io.scalar(st.st_mode) || !io.scalar(st.st_size) || !io.scalar(st.st_mtime) || !io.scalar(st.st_mtim.tv_nsec) ||
                !io.scalar(st.st_ctime) || !io.scalar(st.st_ctim.tv_nsec))) return false;
            if (!io.path(row.path) ||
                !io.scalar(row.state) || row.state > Row::Saved || !io.path(row.temporary) || !io.token(row.staged) ||
                !io.scalar(row.proof.length) || !io.scalar(row.proof.checksum)) return false;
            if (magic != spb1 && (!io.scalar(row.failure) || row.failure > Failure::Unsynced)) return false;
            if (pages) {
                row.source = pages->dimensions(i, sources->size());
                uint8_t skipped = row.skipped;
                if (!io.scalar(skipped) || skipped > 1 || (skipped && (row.state != Row::Unpublished || !row.path.empty())))
                    return false;
                row.skipped = skipped;
                if (row.state != Row::Unpublished && (!SingleExportJournal::stage_name(row.temporary) ||
                    uint64_t(row.proof.length) > row.source.png_bound())) return false;
            }
            if (originals || png_replacements) {
                auto previous = row.previous.value_or(file_version_t{});
                if (!io.token(previous)) return false;
                if (previous.filesystem) {
                    if (row.retained || row.path.empty() || owner.filename_only(row.path) != output_leaf(entry)) return false;
                    row.previous = previous;
                }
                if (originals && !row.path.empty() && (st.st_size <= 0 || image_extension(entry.path).empty() ||
                    image_extension(entry.path) != image_extension(row.path) ||
                    (row.state != Row::Unpublished && row.proof.length != st.st_size))) return false;
            }
            if (magic == spb3 || magic == spb4 || individual) {
                if (!io.scalar(row.source.width) || !io.scalar(row.source.height)) return false;
                if (individual) {
                    uint8_t edited = row.edit.has_value();
                    if (!io.scalar(edited) || edited > 1) return false;
                    if (edited) {
                        if (reading) row.edit.emplace();
                        if (!row.source.valid() || !row.edit->transfer(io) || !row.edit->restorable(row.source)) return false;
                    }
                }
                // Legacy stages have a proof but no measured dimensions.
                if (!(row.source == PngSize{})) {
                    auto size = output_size(row, row.source);
                    if (!size.valid() || (row.state != Row::Unpublished && uint64_t(row.proof.length) > size.png_bound())) return false;
                } else if ((recipe || preset || individual) && row.state != Row::Unpublished) return false;
            }
            if (!row.path.empty() && ((!routed && parent_path(row.path) != folder) || row.path.size() < 5 ||
                (!originals && row.path.compare(row.path.size() - 4, 4, ".png")) || !names.insert(row.path).second ||
                (!pages && (!S_ISREG(st.st_mode) || !has_choice(entry))))) return false;
            if (row.state != Row::Unpublished && (row.path.empty() || !row.staged.filesystem || row.proof.length <= 0 ||
                parent_path(row.temporary) != parent_path(row.path) || row.temporary.compare(row.temporary.rfind('/') + 1, 12, ".szpontview-"))) return false;
            if (!reading) continue;
            if (!pages) {
                if (entry.version.filesystem) entry.pinned.version = entry.version;
                else { st.st_dev = entry.version.generation; st.st_ino = entry.version.inode; }
            }
            row.result = row.skipped ? tr("Skipped: name conflict") : row.state == Row::Saved ? tr("Saved") : row.state == Row::Sync ? tr("Sync pending") :
                         row.state == Row::Staged ? tr("Check publication") : tr("Not published");
        }
        // Old records end directly in a CRC. A legacy replacement has no
        // backup, so it can never authorize removal or restoration.
        if (!pages && (routed || !reading || bytes.size() - io.offset != sizeof(uint32_t))) {
            uint32_t tag = 0x31554842, slot = journal.index(); // BHU1
            if (!io.scalar(tag) || tag != 0x31554842 || !io.scalar(slot) || slot != journal.index()) return false;
            for (auto &row : rows) {
                uint8_t flags = row.skipped | (bool(row.backup.phase) << 1);
                if (!io.scalar(flags) || flags > 3 || !io.scalar(row.undo) || row.undo > Row::Done) return false;
                row.skipped = flags & 1;
                if (row.skipped && row.state != Row::Unpublished) return false;
                if ((flags & 2) && (!row.previous || !row.backup.transfer(io) ||
                    row.backup.phase > ExportUndoJournal::Prepared ||
                    (row.backup.phase == ExportUndoJournal::Preparing && row.state > Row::Staged))) return false;
                if (row.undo && (row.state != Row::Saved || (row.previous && row.backup.phase != ExportUndoJournal::Prepared))) return false;
                if (row.undo && row.previous && (!io.path(row.restore_path) || !io.token(row.restored) ||
                    (row.restore_path.empty() ? row.restored.filesystem || row.undo == Row::Done :
                     !row.restored.filesystem || parent_path(row.restore_path) != parent_path(row.path) ||
                     !SingleExportJournal::stage_name(row.restore_path)))) return false;
                if (reading && row.skipped) row.result = tr("Skipped");
            }
        }
        return io.finish();
    }
    int checkpoint(bool *unchanged = nullptr) {
        std::string bytes;
        journal_error = ENOMEM;
        journal_error = transfer(bytes, false) ? journal.store(bytes, unchanged) : EINVAL;
        return journal_error;
    }
    void prepare(bool all, bool reuse = false) {
        if (!started && !reuse) {
            folder = destination->text();
            while (folder.size() > 1 && folder.back() == '/') folder.pop_back();
            if (folder.empty() || folder.find('\0') != std::string::npos || folder.size() >= 256)
                return message->set_text(tr("Enter an existing output folder"));
            longest = 0;
            individual = !pages && !originals && !preset && per_image->is_checked();
            if (pages) {
                pages->pattern = limit->text();
                if (!pages->valid_pattern()) return message->set_text(tr("Use one {page} and a .png suffix, e.g. album-{page}.png"));
            } else if (!individual) for (char c : limit->text()) {
                if (c < '0' || c > '9' || (longest = longest * 10 + c - '0') > PngSize::max_side)
                    return message->set_text(tr("Use a maximum edge of 1–16384 pixels"));
            }
            if (!pages && !individual && !longest && !limit->text().empty()) return message->set_text(tr("Leave blank for original size"));
            nearest = preset ? preset->frame.resize.nearest : !individual && pixels->is_checked();
            recipe.reset();
            if (!individual && !preset && edits->is_checked()) {
                if (!owner.current_ || owner.loading_ || owner.pasting_ || owner.transforming() || owner.cropping_)
                    return message->set_text(tr("Open an image and finish applying edits before previewing."));
                auto frame = owner.painted_.frame();
                auto reference = owner.current_->original.oriented_size();
                if (!frame.valid(reference)) return message->set_text(tr("Invalid reference image or crop"));
                auto window = frame.resize.source;
                if (frame.crop) window = window.subset(*frame.crop, frame.resize.size);
                if (!window.fits(reference)) return message->set_text(tr("Crop too small for relative export"));
                recipe = Recipe{reference, window, frame.transform};
            }
            parent = folder == picked_folder ? picked_version : file_version_t{};
            sources = std::make_shared<Files>();
            for (size_t i = 0; i < choices.size(); ++i)
                if (pages || all || list->selected_indices().count(i)) sources->push_back(choices[i]);
            if (sources->empty()) return message->set_text(tr("Select at least one image"));
            rows.assign(pages ? pages->count(sources->size()) : sources->size(), {});
            if (individual) for (size_t i = 0; i < rows.size(); ++i) {
                const auto &edit = (*sources)[i].edit;
                if (!edit) continue;
                const auto *selected = edit->selected();
                if (!selected)
                    return message->set_text(tr("Invalid collection edits for image ") + std::to_string(i + 1));
                rows[i].source = edit->reference;
                rows[i].edit = *selected;
            }
        }
        keep = copies->is_checked();
        overwrite = !pages && !keep && replace_files->is_checked();
        progress->set_value(0);
        message->set_text(tr("Checking sources and output names…"));
        operation = Operation::Plan;
        auto job = std::make_shared<Export>();
        job->batch_step = [this](Worker &engine, Export &task) { return plan(engine, task); };
        submit(std::move(job));
    }

    // Never adopt a new version of a replacement during a retry.
    bool replaceable(const Snapshot &disk) const {
        if (!disk.version.filesystem || !S_ISREG(disk.info.st_mode) || disk.info.st_nlink != 1) return false;
        for (const auto &entry : *sources)
            if (disk.matches_token(entry.version) || disk.same_object(entry.pinned)) return false;
        return true;
    }
    std::string output_leaf(const Entry &entry) const {
        auto leaf = owner.filename_only(entry.path);
        if (!originals) {
            auto dot = leaf.rfind('.');
            if (dot && dot != std::string::npos) leaf.resize(dot);
            leaf += ".png";
        }
        return leaf;
    }
    void plan_copy(PngNames &names, const Entry &entry, Row &row, Export &task) {
        auto leaf = output_leaf(entry);
        auto path = folder + (folder == "/" ? "" : "/") + leaf;
        if (row.previous && !overwrite && row.state == Row::Unpublished && !row.backup.phase) {
            names.reserved.erase(row.path);
            row.path.clear();
            row.previous.reset();
        }
        if (!row.path.empty()) {
            FilePicker::SaveTarget output{row.path, parent, row.previous};
            row.conflict = output.conflict() != nullptr;
            if (row.previous && !row.conflict) {
                Snapshot disk;
                row.conflict = !overwrite || !disk.lookup(row.path) || !replaceable(disk) || access(row.path.c_str(), W_OK);
            }
            row.ready = !row.conflict;
            row.result = row.conflict ? tr("Destination changed or blocked") : row.previous ? tr("REPLACE") :
                         row.path != path ? tr("Keep both") : tr("Ready");
            return;
        }
        std::string chosen;
        // The row's private backup slot cannot be reused for another target.
        int error = names.choose(folder, entry.path, keep || (overwrite && row.retained), task.cancelled, chosen, originals);
        if (!error) {
            row.path = std::move(chosen);
            row.ready = true;
            row.result = row.path == path ? tr("Ready") : parent_path(entry.path) == folder ?
                         tr("Same file: keep both") : tr("Collision: keep both");
            return;
        }
        if (error != EEXIST) { row.result = viewer_error(error); return; }
        row.skipped = true;
        File file(path, O_NOFOLLOW);
        Snapshot disk;
        bool present = disk.capture(file.fd);
        if (present && disk.same_object(entry.pinned)) row.result = tr("Skipped: same file · ") + leaf;
        else if (!overwrite || row.retained || names.reserved.count(path)) row.result = tr("Skipped: name conflict · ") + leaf;
        else if (!present || !replaceable(disk) || access(path.c_str(), W_OK)) row.result = tr("Skipped: protected · ") + leaf;
        else if (disk.info.st_size <= 0 || disk.info.st_size > ExportUndoJournal::limit)
            row.result = tr("Skipped: backup requires 1 B–80 MiB · ") + leaf;
        else {
            names.reserved.insert(path);
            row.path = path;
            row.previous = disk.version;
            row.skipped = false;
            row.ready = true;
            row.result = tr("REPLACE");
        }
    }

    void plan_page(size_t i, PngNames &names, Worker &engine, Export &task) {
        auto &row = rows[i];
        const bool new_copy = int(i) == resolve;
        if (!new_copy && row.skipped && !keep) {
            row.conflict = true;
            row.result = tr("Skipped: name conflict");
            return;
        }
        if (!new_copy && row.state != Row::Unpublished && !verify(row, task)) return;
        const bool published = !new_copy && (row.state == Row::Saved || row.state == Row::Sync);
        for (size_t j = pages->first(i); j < pages->end(i, sources->size()); ++j) {
            if (task.cancelled) return;
            Snapshot named;
            if ((*sources)[j].audit(named) != Entry::Valid) {
                // A source conflict cannot invalidate an already verified PNG
                // or turn a directory sync retry into a second render.
                if (published) {
                    row.result += tr(" · source ") + std::to_string(j + 1) + tr(" changed");
                    return;
                }
                row.conflict = true;
                row.result = tr("Source ") + std::to_string(j + 1) + tr(" changed; restore or start a new plan");
                return;
            }
            const auto &entry = (*sources)[j];
            if (!published && entry.edit) {
                Worker::Job input;
                PngSize size;
                input.measure = &size;
                input.generation = task.generation;
                input.document = std::make_shared<Document>();
                input.document->collection = sources;
                input.document->position = j;
                input.document->path = entry.path;
                if (!entry.edit->selected() || !engine.decode(input) || !(size == entry.edit->reference)) {
                    row.conflict = true;
                    row.result = tr("Source ") + std::to_string(j + 1) + ": " +
                                 (input.error ? input.error : tr("Edit dimensions do not match"));
                    return;
                }
            }
        }
        if (published) return;
        if (new_copy || row.path.empty()) {
            std::string chosen;
            int error = names.choose(folder, pages->name(i), keep || new_copy, task.cancelled, chosen);
            if (error) {
                row.conflict = error == EEXIST;
                if (row.path.empty()) row.skipped = row.conflict;
                row.result = row.conflict ? tr("Skipped: name conflict") : viewer_error(error);
                return;
            }
            row = {};
            row.path = std::move(chosen);
        }
        FilePicker::SaveTarget target{row.path, parent, std::nullopt};
        row.conflict = target.conflict() != nullptr;
        row.ready = !row.conflict;
        row.result = row.conflict ? tr("Destination changed") : row.state == Row::Staged ? tr("Staged; publish") : tr("Ready");
        if (row.ready && row.path.substr(row.path.rfind('/') + 1) != pages->name(i)) row.result += tr(" · keep both");
    }

    // Source drift is independent of the proof for an already published PNG.
    void audit_source(size_t i) {
        if (pages) return;
        Snapshot named;
        rows[i].source_changed = (*sources)[i].audit(named) != Entry::Valid;
    }

    // Worker only. The UI reads the plan after the ready_export handoff.
    int plan(Worker &engine, Export &task) {
        if (rows.size() > 4096) return E2BIG;
        if (!absolute(folder) || folder.size() >= 256) return ENAMETOOLONG;
        File dir(folder, O_DIRECTORY | O_NOFOLLOW);
        Snapshot target;
        if (!target.capture(dir.fd)) return errno;
        if (!target.version.filesystem) return EOPNOTSUPP;
        if (parent.filesystem && !target.matches_token(parent)) return EAGAIN;
        parent = target.version;
        if (!prior_rows.empty() && access(folder.c_str(), W_OK | X_OK)) return errno;
        PngNames names;
        // Even a missing collection member must not be recreated as another
        // image's output. Compare directory identity as well as spelling.
        for (auto &entry : *sources) {
            if (task.cancelled) return ECANCELED;
            if (!absolute(entry.path)) return ENAMETOOLONG;
            if (target.matches_token(entry.parent) || parent_path(entry.path) == folder)
                names.reserved.insert(folder + (folder == "/" ? "" : "/") + entry.path.substr(entry.path.rfind('/') + 1));
        }
        for (auto &row : rows) {
            if (task.cancelled) return ECANCELED;
            // A staged intent may already have been renamed. Only a proven
            // unpublished stage can be superseded by a different destination.
            if (!prior_rows.empty() && !row.undo && (!target.matches_token(binding(row)) ||
                (!row.path.empty() && parent_path(row.path) != folder)) &&
                (row.state == Row::Unpublished || (row.state == Row::Staged && verify(row, task) && row.state == Row::Staged))) {
                if (row.backup.phase)
                    row.retained = RetainedCopy{row.path, binding(row), *row.previous, row.backup};
                row.backup = {};
                row.previous.reset();
                row.path.clear();
                row.temporary.clear();
                row.staged = {};
                row.proof = {};
                row.failure = Failure::Clear;
                row.state = Row::Unpublished;
                row.skipped = false;
                row.directory = parent;
            }
            if (row.path.empty()) continue;
            names.reserved.insert(row.path);
            if (target.matches_token(binding(row)))
                names.reserved.insert(folder + (folder == "/" ? "" : "/") + row.path.substr(row.path.rfind('/') + 1));
        }
        std::vector<size_t> pending_copies;
        for (size_t i = 0; i < rows.size(); ++i) {
            if (task.cancelled) return ECANCELED;
            auto &row = rows[i];
            row.ready = row.conflict = row.source_changed = false;
            if (row.undo) continue;
            if (row.state == Row::Staged && !target.matches_token(binding(row))) {
                verify(row, task);
                if (row.state == Row::Staged) {
                    row.conflict = true;
                    row.result = tr("Reconnect original folder to check publication");
                }
                continue;
            }
            if (pages) {
                plan_page(i, names, engine, task);
                continue;
            }
            row.skipped = false;
            auto &entry = (*sources)[i];
            const bool resolve_this = int(i) == resolve;
            if (!resolve_this && row.state != Row::Unpublished) {
                // Published copies remain valid independently of the originals.
                if (!verify(row, task) || row.state != Row::Staged) {
                    audit_source(i);
                    continue;
                }
            }
            Snapshot file, dir_before, dir_after;
            auto path = parent_path(entry.path);
            if (!dir_before.lookup(path, true) || !file.lookup(entry.path) || !dir_after.lookup(path, true)) {
                row.source_changed = row.conflict = true;
                row.result = tr("Source unavailable");
                continue;
            }
            if (!S_ISREG(file.info.st_mode) || !dir_before.same_object(dir_after) ||
                ((!resolve_this || individual) && !entry.accepts(file))) {
                row.source_changed = true;
                row.conflict = true;
                row.result = individual ? tr("Restore original") : tr("Source or folder changed");
                continue;
            }
            if (originals && (file.info.st_size <= 0 || image_extension(entry.path).empty())) {
                row.skipped = true;
                row.result = tr("Skipped: empty or unsupported file");
                continue;
            }
            if (resolve_this) {
                std::string chosen;
                int error = names.choose(folder, entry.path, true, task.cancelled, chosen, originals);
                if (error) {
                    row.conflict = true;
                    row.result = viewer_error(error);
                    continue;
                }
                Row replacement;
                replacement.retained = row.retained;
                if (individual) {
                    replacement.source = row.source;
                    replacement.edit = row.edit;
                }
                row = std::move(replacement);
                row.path = std::move(chosen);
            }
            entry.pinned = file;
            entry.version = file.token();
            entry.parent = dir_before.token();
            pending_copies.push_back(i);
        }
        // Pin every input first: a later selection may alias an earlier
        // replacement candidate through a different directory or symlink.
        for (size_t i : pending_copies) {
            if (task.cancelled) return ECANCELED;
            plan_copy(names, (*sources)[i], rows[i], task);
        }
        ExportCapacity disk(folder);
        std::string bytes;
        if (!transfer(bytes, false)) return EINVAL;
        size_t journal_bytes = bytes.size();
        for (size_t i = 0; i < rows.size(); ++i) {
            if (task.cancelled) return ECANCELED;
            if (!rows[i].ready || rows[i].state != Row::Unpublished) continue;
            if (pages) {
                disk.png(rows[i].source);
                journal_bytes += folder.size() + (folder == "/" ? 0 : 1) + 24;
                continue;
            }
            if (rows[i].previous) {
                if (rows[i].backup.phase == ExportUndoJournal::Preparing) {
                    file_version_t payload{};
                    if (szpont_lversion(backup_path(i).c_str(), &payload) && errno == ENOENT)
                        disk.backup(rows[i].backup.previous.length);
                }
                if (!rows[i].backup.phase) {
                    Snapshot previous;
                    if (!previous.lookup(rows[i].path) || !ExportUndoJournal::same(previous.version, *rows[i].previous) ||
                        previous.info.st_size <= 0 || previous.info.st_size > ExportUndoJournal::limit) {
                        rows[i].ready = false;
                        rows[i].conflict = true;
                        rows[i].result = tr("Cannot preserve previous version");
                        continue;
                    }
                    disk.backup(previous.info.st_size);
                    journal_bytes += sizeof(file_version_t) + sizeof(PngProof) + 1;
                }
            }
            if (originals) {
                disk.original((*sources)[i].pinned.info.st_size);
                journal_bytes += folder.size() + (folder == "/" ? 0 : 1) + 24;
                continue;
            }
            Worker::Job input;
            PngSize size;
            input.measure = &size;
            input.generation = task.generation;
            input.document = std::make_shared<Document>();
            input.document->collection = sources;
            input.document->position = i;
            input.document->path = (*sources)[i].path;
            auto &row = rows[i];
            if (!engine.decode(input)) {
                if (task.cancelled) return ECANCELED;
                row.ready = false;
                row.conflict = input.conflict;
                audit_source(i);
                row.result = input.error ? input.error : tr("Cannot measure image");
                continue;
            }
            auto result = output_size(row, size);
            if (!result.valid() || (row.source.valid() && !(row.source == size))) {
                row.ready = false;
                row.conflict = row.source.valid();
                row.source_changed = individual && row.conflict;
                row.skipped = !row.conflict;
                row.result = row.conflict ? tr("Source dimensions changed") : tr("Skipped: incompatible crop or dimensions");
                continue;
            }
            row.source = size;
            disk.png(result);
            journal_bytes += folder.size() + (folder == "/" ? 0 : 1) + 24;
        }
        if (journal_bytes > BatchExportJournal::maximum) return EFBIG;
        disk.journal(journal_bytes, journal.size());
        tight = disk.insufficient();
        estimate = disk.summary(originals);
        log_estimate = disk.log(originals);
        return 0;
    }
    std::string backup_path(size_t i) const {
        return journal.backup_path(i);
    }
    bool backup_current(size_t i) const {
        const auto &backup = rows[i].backup;
        return backup.phase == ExportUndoJournal::Prepared && backup.current_path(backup_path(i));
    }
    int protect_copy(Row &row, Export &task) {
        auto &backup = row.backup;
        File input(row.path, O_NOFOLLOW);
        Snapshot disk;
        if (!disk.capture(input.fd) || !replaceable(disk) || !ExportUndoJournal::same(disk.version, *row.previous))
            return EAGAIN;
        if (disk.info.st_size <= 0 || disk.info.st_size > ExportUndoJournal::limit) return EFBIG;
        if (!backup.phase) {
            backup.previous.length = disk.info.st_size;
            if (int error = backup.capacity()) return error;
            if (int error = backup.previous.measure(input.fd, task.cancelled)) return error;
            backup.phase = ExportUndoJournal::Preparing;
            if (int error = checkpoint()) return error;
        }
        auto path = backup_path(cursor);
        File saved(path, O_NOFOLLOW);
        if (saved.fd < 0) {
            if (errno != ENOENT || backup.phase != ExportUndoJournal::Preparing) return EAGAIN;
            // Keep ambiguous publication evidence out of subsequent checkpoints.
            auto prepared = backup;
            if (int error = prepared.prepare_named(journal.backup(cursor), input.fd, *row.previous, task.cancelled))
                return error;
            backup = prepared;
        } else {
            if (backup.phase == ExportUndoJournal::Prepared)
                return backup.verified(saved.fd, task.cancelled) && backup_current(cursor) ? 0 : EAGAIN;
            // Crash between the payload barrier and the prepared checkpoint.
            auto prepared = backup;
            if (fversion(saved.fd, &prepared.payload) || !prepared.verified(saved.fd, task.cancelled) ||
                backup.previous.verify(input.fd, task.cancelled) || !sync_parent_directory(path)) return EAGAIN;
            prepared.phase = ExportUndoJournal::Prepared;
            backup = prepared;
        }
        return checkpoint();
    }
    int forget_group(Export &task) {
        auto root = ProfileIO::profile_directory();
        for (size_t i = 0; i < rows.size(); ++i) {
            auto &backup = rows[i].retained ? rows[i].retained->backup : rows[i].backup;
            if (!backup.phase) continue;
            auto path = backup_path(i);
            auto expected = backup;
            if (expected.phase == ExportUndoJournal::Preparing) {
                File saved(path, O_NOFOLLOW);
                if (saved.fd < 0 && errno == ENOENT) continue;
                if (saved.fd < 0 || fversion(saved.fd, &expected.payload) || !expected.verified(saved.fd, task.cancelled))
                    return EAGAIN;
            }
            auto epoch = szpont_tree_epoch();
            file_version_t named{}, dir{};
            if (szpont_lversion(path.c_str(), &named)) {
                if (errno == ENOENT) continue;
                return errno;
            }
            if (!journal.current() || !ExportUndoJournal::same(named, expected.payload) ||
                szpont_lversion(root.c_str(), &dir) ||
                szpont_publish_sibling(path.c_str(), nullptr, &named, nullptr, &dir, epoch)) return EAGAIN;
        }
        return journal.forget();
    }
    bool has_queued() const {
        return std::any_of(rows.begin(), rows.end(), [](const Row &row) { return row.undo == Row::Queued; });
    }
    const ExportUndoJournal &previous_image(size_t index) const {
        const auto &row = rows[index];
        return row.retained ? row.retained->backup : row.backup;
    }
    const std::string &previous_path(size_t index) const {
        const auto &row = rows[index];
        return row.retained ? row.retained->path : row.path;
    }
    void choose_links() {
        if (active || blocked || !recorded || preview || !recovered.empty() || (picker && picker->is_visible())) return;
        picker = std::make_shared<ViewPicker>(tr("Find completed exports in moved folder"), false, "/", this);
        picker->choose_directory().connect([this](const std::string &path, file_version_t version) {
            if (active || blocked || preview || !recorded || !recovered.empty()) return;
            link_folder = path;
            link_parent = version;
            check_links(false);
        });
        picker->show();
    }
    void check_links(bool apply) {
        operation = apply ? Operation::ApplyLinks : Operation::FindLinks;
        message->set_text(apply ? tr("Rechecking verified results…") : tr("Checking completed exports by version and checksum…"));
        auto job = std::make_shared<Export>();
        job->batch_step = [this, apply](Worker &, Export &task) {
            using Log = SingleExportJournal;
            File dir(link_folder, O_DIRECTORY | O_NOFOLLOW);
            Snapshot bound;
            if (!link_parent.filesystem || !bound.capture(dir.fd) || !bound.matches_token(link_parent) || !journal.current())
                return EAGAIN;
            // Reserve other outputs (including pending names) and inputs.
            // A conflicting spelling must not become an undo destination.
            std::set<std::string> reserved;
            for (const auto &source : *sources)
                if (bound.matches_token(source.parent) || parent_path(source.path) == link_folder)
                    reserved.insert(Log::relocated(link_folder, source.path));
            for (const auto &row : rows) if (!row.path.empty() &&
                (parent_path(row.path) == link_folder || (bound.matches_token(binding(row)) && row.state != Row::Saved)))
                reserved.insert(Log::relocated(link_folder, row.path));
            auto proposed = rows;
            auto inspect = [&](size_t i) {
                auto &row = proposed[i];
                row.path = Log::relocated(link_folder, row.path);
                row.temporary = Log::relocated(link_folder, row.temporary);
                row.directory = bound.version;
                auto match = Log::candidate(row.path, row.temporary, row.staged);
                if (match != Match::Verified) return match;
                if (reserved.count(row.path)) return Match::Ambiguous;
                return verify(row, task) && row.confirmed() ? Match::Verified : Match::Changed;
            };
            if (!apply) {
                links.clear();
                for (size_t i = 0; i < rows.size(); ++i) {
                    if (task.cancelled) return ECANCELED;
                    const auto &row = rows[i];
                    if (row.state != Row::Saved || row.undo || parent_path(row.path) == link_folder) continue;
                    file_version_t old{};
                    if (!szpont_lversion(row.path.c_str(), &old) && ExportUndoJournal::same(old, row.staged)) continue;
                    links.emplace_back(i, inspect(i));
                }
                return 0;
            }
            for (auto [i, match] : links) if (match == Match::Verified) {
                if (task.cancelled) return ECANCELED;
                if (inspect(i) != Match::Verified) return EAGAIN;
            }
            std::string bytes;
            // Leave the default route for unfinished items alone.
            bool move_route = std::all_of(proposed.begin(), proposed.end(), [&](const Row &row) {
                return row.confirmed() && parent_path(row.path) == link_folder;
            });
            if (!transfer(bytes, false, &proposed, move_route)) return EINVAL;
            journal_error = ENOMEM;
            journal_error = journal.relink(bytes, [&] {
                file_version_t named{};
                for (auto [i, match] : links) if (match == Match::Verified) {
                    const auto &row = proposed[i];
                    if (task.cancelled || Log::candidate(row.path, row.temporary, row.staged) != Match::Verified) return false;
                }
                return !szpont_lversion(link_folder.c_str(), &named) && ExportUndoJournal::same(named, bound.version);
            });
            if (!journal_error) {
                rows.swap(proposed);
                if (move_route) {
                    folder.swap(link_folder);
                    parent = link_parent;
                }
            }
            return journal_error;
        };
        submit(job);
    }
    void show_links() {
        std::vector<ViewEntry> items;
        size_t verified = 0, ambiguous = 0;
        for (auto [i, match] : links) {
            const auto &path = rows[i].path;
            verified += match == Match::Verified;
            ambiguous += match == Match::Ambiguous;
            items.push_back({SingleExportJournal::describe(match) + " · " + path + " → " + link_folder,
                             SingleExportJournal::relocated(link_folder, path), {}});
        }
        list->set_entries(std::move(items));
        capacity->set_text(tr("New location: ") + link_folder);
        totals->set_text(std::to_string(verified) + tr(" verified · ") + std::to_string(ambiguous) + tr(" ambiguous · ") +
                         std::to_string(links.size() - verified - ambiguous) + tr(" changed or missing"));
        message->set_text(tr("Only verified results and their undo paths will change. No images will be written."));
        controls();
    }
    void choose_recovery() {
        if (active || blocked || !recorded || preview || !recovered.empty() || (picker && picker->is_visible())) return;
        std::vector<size_t> indices;
        for (int index : list->selected_indices())
            if (size_t(index) < rows.size()) indices.push_back(index);
        if (indices.empty()) return message->set_text(tr("Ctrl/Shift: select replacements to recover their previous images."));
        picker = std::make_shared<ViewPicker>(tr("Recover previous images to another folder"), false, "/", this);
        picker->choose_directory().connect([this, indices](const std::string &path, file_version_t version) {
            if (active || blocked || !recorded || preview || !recovered.empty()) return;
            recovery_indices = indices;
            recovered.assign(indices.size(), {});
            recovery_folder = path;
            recovery_parent = version;
            destination->set_text(path);
            list->set_entries({});
            plan_recovery();
        });
        picker->show();
    }
    void plan_recovery() {
        operation = Operation::PlanRecovery;
        recovery_space.reset();
        message->set_text(tr("Checking private backup versions, contents and available names…"));
        auto job = std::make_shared<Export>();
        job->batch_step = [this](Worker &, Export &task) {
            if (!journal.current()) return EAGAIN;
            if (recovery_folder.size() + 25 >= 256) return ENAMETOOLONG;
            File dir(recovery_folder, O_DIRECTORY | O_NOFOLLOW);
            Snapshot target;
            if (!recovery_parent.filesystem || !target.capture(dir.fd) || !target.matches_token(recovery_parent)) return EAGAIN;
            if (access(recovery_folder.c_str(), W_OK | X_OK)) return errno;
            PngNames names;
            for (const auto &row : rows) {
                if (target.matches_token(binding(row)) || (!row.path.empty() && parent_path(row.path) == recovery_folder) ||
                    (row.retained && (target.matches_token(row.retained->parent) || parent_path(row.retained->path) == recovery_folder)))
                    return EINVAL;
            }
            for (const auto &entry : *sources)
                if (target.matches_token(entry.parent) || parent_path(entry.path) == recovery_folder)
                    names.reserved.insert(recovery_folder + (recovery_folder == "/" ? "" : "/") + owner.filename_only(entry.path));
            for (const auto &item : recovered) if (item.state != Row::Unpublished) names.reserved.insert(item.path);
            for (size_t n = 0; n < recovered.size(); ++n) {
                if (task.cancelled) return ECANCELED;
                auto &item = recovered[n];
                if (item.state != Row::Unpublished) {
                    item.ready = verify(item, task) && item.state == Row::Sync;
                    continue;
                }
                auto index = recovery_indices[n];
                const auto &backup = previous_image(index);
                item.ready = false;
                item.path.clear();
                if (backup.phase != ExportUndoJournal::Prepared) {
                    item.result = tr("No confirmed backup");
                    continue;
                }
                File input(backup_path(index), O_NOFOLLOW);
                if (!backup.available(journal, index, input.fd, task.cancelled)) {
                    item.result = input.fd < 0 ? tr("Backup missing or inaccessible") : tr("Backup changed or damaged");
                    continue;
                }
                const auto &from = previous_path(index);
                if (int error = names.choose(recovery_folder, from, true, task.cancelled, item.path, true)) {
                    item.path.clear();
                    item.result = viewer_error(error);
                    continue;
                }
                item.directory = recovery_parent;
                item.proof = backup.previous;
                item.ready = true;
                item.result = owner.filename_only(from) == owner.filename_only(item.path) ? tr("Verified") : tr("Conflict: keep both");
            }
            if (task.cancelled) return ECANCELED;
            if (!journal.current()) return EAGAIN;
            recovery_space.emplace(recovery_folder);
            return 0;
        };
        submit(job);
    }
    void recovery_report() {
        size_t done = 0, pending = 0, skipped = 0, unavailable = 0;
        uint64_t bytes = 0;
        auto disk = recovery_space;
        std::vector<ViewEntry> items;
        for (size_t n = 0; n < recovered.size(); ++n) {
            const auto &item = recovered[n];
            const auto &from = previous_path(recovery_indices[n]);
            Message label = item.result;
            if (item.confirmed()) { ++done; label = tr("Recovered"); }
            else if (item.skipped) { ++skipped; label = tr("Skipped · ") + label; }
            else if (item.ready || !disk) {
                ++pending;
                label = tr("Pending · ") + label;
                if (disk && item.state == Row::Unpublished) {
                    bytes += item.proof.length;
                    disk->original(item.proof.length);
                }
            } else ++unavailable;
            label += "   " + owner.filename_only(from);
            if (!item.path.empty()) label += " → " + owner.filename_only(item.path) + " · " + std::to_string(item.proof.length) + " B";
            items.push_back({label, from + " → " + item.path, {}});
        }
        parameters->set_text(tr("Previous images · independent copies · exports and Undo history stay intact"));
        list->set_entries(std::move(items));
        capacity->set_text(disk ? std::to_string(bytes) + tr(" B needed · ") + disk->summary(true) : tr("Recheck before recovery"));
        log_capacity->set_text(tr("Conflicts use numbered copies. Select rows and click Skip / include to change the plan."));
        progress->set_value(float(done) / recovered.size());
        totals->set_text(std::to_string(done) + tr(" recovered · ") + std::to_string(pending) + tr(" pending · ") +
                         std::to_string(skipped) + tr(" skipped · ") + std::to_string(unavailable) + tr(" unavailable"));
        message->set_text(done ? tr("Select recovered files to open or show in folder. Recheck to refresh pending names.") :
                                tr("Review names and space. Recheck if a file or backup changes."));
        controls();
    }
    void advance_recovery() {
        while (cursor < recovered.size() && (!recovered[cursor].ready || recovered[cursor].skipped)) ++cursor;
        if (cursor == recovered.size()) return recovery_report();
        operation = Operation::RecoverRow;
        progress->set_value(float(cursor) / recovered.size());
        message->set_text(tr("Recovering · ") + recovered[cursor].path);
        list->set_selected(cursor);
        auto job = std::make_shared<Export>();
        job->batch_step = [this](Worker &engine, Export &task) {
            auto &item = recovered[cursor];
            if (item.state == Row::Sync) {
                if (!verify(item, task)) return EAGAIN;
                restore(item, task);
                return task.reconcile();
            }
            auto index = recovery_indices[cursor];
            const auto &backup = previous_image(index);
            File input(backup_path(index), O_NOFOLLOW);
            if (!backup.available(journal, index, input.fd, task.cancelled)) {
                if (!task.cancelled) {
                    item.ready = false;
                    item.result = tr("Backup missing, changed or damaged");
                }
                return EAGAIN;
            }
            task.copy_fd = input.fd;
            task.proof = backup.previous;
            task.target = {item.path, recovery_parent, std::nullopt};
            task.publication_guard = [this, index, &task] {
                const auto &saved = previous_image(index);
                return task.proof.checksum == saved.previous.checksum && saved.current_path(backup_path(index)) && journal.current();
            };
            int error = engine.save(task);
            recovery_space.emplace(recovery_folder);
            return error;
        };
        submit(job);
    }
    void finish_recovery(Export &job) {
        int error = job.error;
        if (operation == Operation::RecoverRow) {
            auto &item = recovered[cursor];
            if (job.outcome == Export::Published) {
                item.staged = job.staged;
                item.temporary = std::move(job.temporary);
                item.state = error ? Row::Sync : Row::Saved;
                item.ready = bool(error);
                item.result = error ? tr("Published; sync pending") : tr("Recovered");
            } else if (error && item.ready && !job.cancelled) {
                item.result = error == EAGAIN ? tr("File or folder changed; recheck") : viewer_error(error);
            }
            ++cursor;
            if (!job.cancelled && error != ECANCELED && BatchExportJournal::classify(error) == Failure::Clear)
                return advance_recovery();
        }
        recovery_report();
        if (job.cancelled || error == ECANCELED) message->set_text(tr("Cancelled. Completed files are kept; retry pending items."));
        else if (error == EINVAL) message->set_text(tr("Choose a different folder from the export. Go back to history to select it."));
        else if (error) message->set_text(error == ENOSPC ? tr("No space left. Free space, recheck and retry pending items.") : viewer_error(error));
    }
    void queue_undo(bool marked) {
        if (active || blocked || !recorded || preview || (picker && picker->is_visible())) return;
        std::set<int> selected;
        size_t replacements = 0;
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto &row = rows[i];
            if ((marked && !list->selected_indices().count(i)) || row.state != Row::Saved || row.undo ||
                row.conflict || (row.previous && row.backup.phase != ExportUndoJournal::Prepared)) continue;
            selected.insert(i);
            if (row.previous) ++replacements;
        }
        if (selected.empty()) return message->set_text(tr("No eligible confirmed outputs. Check selection or retry pending undo."));
        if (selected != undo_selection || consent_selected != marked) {
            controls();
            undo_selection = selected;
            consent_selected = marked;
            (marked ? undo_marked : undo_all)->set_text(tr("Confirm"));
            return message->set_text(tr("Remove ") + std::to_string(selected.size() - replacements) + tr(" new files and restore ") +
                std::to_string(replacements) + tr(" backups? Click again to confirm."));
        }
        for (int i : selected) rows[i].undo = Row::Queued;
        selected_rows = std::move(selected);
        operation = Operation::QueueUndo;
        auto job = std::make_shared<Export>();
        job->batch_step = [this](Worker &, Export &) { return checkpoint(); };
        cursor = 0;
        submit(job);
    }
    void advance_undo() {
        while (cursor < rows.size() && (rows[cursor].undo != Row::Queued ||
               (!selected_rows.empty() && !selected_rows.count(cursor)))) ++cursor;
        if (cursor == rows.size()) return report(false);
        operation = Operation::UndoRow;
        message->set_text(tr("Undo · ") + rows[cursor].path);
        progress->set_value(float(cursor) / rows.size());
        auto job = std::make_shared<Export>();
        job->batch_step = [this](Worker &engine, Export &task) {
            auto &row = rows[cursor];
            if (int error = undo_row(engine, task, row)) return error;
            row.undo = Row::Done;
            row.failure = Failure::Clear;
            return checkpoint();
        };
        submit(job);
    }
    int undo_row(Worker &engine, Export &task, Row &row) {
        const auto parent = binding(row);
        const auto folder = parent_path(row.path);
        if (task.cancelled || !journal.current()) return EAGAIN;
        // A reload may have observed an intent whose directory barrier failed.
        if (!sync_parent_directory(backup_path(cursor))) return EIO;
        Snapshot output;
        output.version = row.staged;
        for (const auto &source : *sources)
            if (row.path == source.path || output.matches_token(source.version) ||
                (source.parent.filesystem && source.parent.filesystem == parent.filesystem &&
                 source.parent.inode == parent.inode && source.parent.generation == parent.generation &&
                 row.path.substr(row.path.rfind('/') + 1) == source.path.substr(source.path.rfind('/') + 1))) return EACCES;
        if (!row.previous) {
            File dir(folder, O_DIRECTORY | O_NOFOLLOW);
            Snapshot bound;
            file_version_t named{};
            if (dir.fd < 0) return EAGAIN;
            if (!szpont_lversion(row.path.c_str(), &named)) {
                if (!verify(row, task)) return EAGAIN;
                auto epoch = szpont_tree_epoch();
                if (!bound.capture(dir.fd) || !bound.matches_token(parent) || !journal.current() || task.cancelled ||
                    szpont_publish_sibling(row.path.c_str(), nullptr, &row.staged, nullptr, &bound.version, epoch)) return EAGAIN;
            } else if (errno != ENOENT) return EAGAIN;
            // A crash after unlink may leave only the queued intent. Never
            // unlink a recreated name; just finish the directory barrier.
            if (fsync(dir.fd) || !bound.capture(dir.fd) || !bound.matches_token(parent) ||
                szpont_lversion(folder.c_str(), &named) || !ExportUndoJournal::same(named, bound.version) ||
                !szpont_lversion(row.path.c_str(), &named) || errno != ENOENT) return EAGAIN;
            return 0;
        }
        task.target = {row.path, parent, row.staged};
        task.proof = row.backup.previous;
        task.publication_guard = [this] { return journal.current() && backup_current(cursor); };
        if (!row.restore_path.empty()) {
            task.folder = folder;
            task.directory = std::make_unique<File>(folder, O_DIRECTORY | O_NOFOLLOW);
            task.temporary = row.restore_path;
            task.staged = row.restored;
            task.outcome = Export::Unknown;
            if (int error = task.reconcile(0, true)) return error;
            bool published = task.outcome == Export::Published;
            File staged(published ? row.path : row.restore_path, O_NOFOLLOW);
            if (!task.verified(staged.fd)) return EAGAIN;
            if (published) return task.reconcile();
        }
        File backup(backup_path(cursor), O_NOFOLLOW);
        if (!backup_current(cursor) || !row.backup.verified(backup.fd, task.cancelled) || !verify(row, task)) return EAGAIN;
        if (row.restore_path.empty()) {
            task.copy_fd = backup.fd;
            task.before_publish = [this, &task, &row] {
                task.checkpoint_unchanged = true;
                if (task.proof.checksum != row.backup.previous.checksum || !backup_current(cursor)) return EAGAIN;
                row.restore_path = task.temporary;
                row.restored = task.staged;
                return checkpoint(&task.checkpoint_unchanged);
            };
            return engine.save(task);
        }
        auto epoch = szpont_tree_epoch();
        Snapshot dir;
        if (!dir.capture(task.directory->fd) || !dir.matches_token(parent) || !task.publication_guard() ||
            task.target.conflict() || access(row.path.c_str(), W_OK) || task.cancelled ||
            szpont_publish_sibling(row.restore_path.c_str(), row.path.c_str(), &row.restored, &row.staged,
                                   &dir.version, epoch)) return EAGAIN;
        task.outcome = Export::Published;
        return task.reconcile();
    }
    void restore(const Row &row, Export &output) {
        output.target = {row.path, binding(row), row.previous};
        output.folder = parent_path(row.path);
        output.directory = std::make_unique<File>(output.folder, O_DIRECTORY | O_NOFOLLOW);
        output.temporary = row.temporary;
        output.staged = row.staged;
        output.outcome = row.state == Row::Staged ? Export::Unknown : Export::Published;
    }
    int resume_stage(Worker &engine, Export &output) {
        restore(rows[cursor], output);
        if (int error = output.reconcile(0, true)) return error;
        if (output.outcome == Export::Published) return output.reconcile();
        // Only an intact stage and the reviewed destination qualify.
        // Bind the source and directory checks to the actual rename epoch.
        auto epoch = szpont_tree_epoch();
        Snapshot directory;
        if (pages) {
            if (int error = output.check_sources()) return error;
        } else {
            const auto &entry = (*sources)[cursor];
            Snapshot source;
            if (!source.lookup(entry.path) || !entry.accepts(source)) return EAGAIN;
        }
        if (!directory.capture(output.directory->fd) || !directory.matches_token(output.target.parent) ||
            !journal.current() || output.target.conflict()) return EAGAIN;
        if (output.target.version) {
            Snapshot disk;
            if (!overwrite || !journal.current() || !backup_current(cursor) || !disk.lookup(output.target.path) || !replaceable(disk) ||
                access(output.target.path.c_str(), W_OK)) return EAGAIN;
        }
        pthread_mutex_lock(&engine.mutex);
        if (engine.stopping || output.cancelled) {
            pthread_mutex_unlock(&engine.mutex);
            return ECANCELED;
        }
        int rc = szpont_publish_sibling(output.temporary.c_str(), output.target.path.c_str(), &output.staged,
                                        output.target.version ? &*output.target.version : nullptr, &directory.version, epoch);
        int cause = rc ? errno : 0;
        output.outcome = rc ? Export::Unknown : Export::Published;
        pthread_mutex_unlock(&engine.mutex);
        return output.reconcile(cause);
    }
    int export_row(Worker &engine, Export &output) {
        auto &row = rows[cursor];
        row.failure = Failure::Clear;
        if (pages) {
            auto first = pages->first(cursor), end = pages->end(cursor, sources->size());
            output.sheet = std::make_shared<Files>(sources->begin() + first, sources->begin() + end);
            output.layout = pages->layout;
            output.rebuilding = output.confirmed = true;
        }
        int error = 0;
        if (row.previous && row.state != Row::Sync) {
            error = protect_copy(row, output);
            if (error) output.conflict = tr("Backup not confirmed; destination kept");
            output.publication_guard = [this] { return journal.current() && backup_current(cursor); };
        }
        if (!error) error = row.state == Row::Unpublished ? convert(engine, output) : resume_stage(engine, output);
        if (error) audit_source(cursor);
        row.failure = BatchExportJournal::classify(error);
        if (journal_error) {
            journal.note(cursor, journal.sync_pending ? Failure::Unsynced : row.failure);
            return journal_error;
        }
        if (output.outcome == Export::Published) {
            row.state = error ? Row::Sync : Row::Saved;
            if (error && row.failure == Failure::Clear) row.failure = Failure::Unsynced;
        }
        if (output.outcome == Export::Published || row.failure != Failure::Clear) {
            if (int failure = checkpoint()) {
                journal.note(cursor, row.failure != Failure::Clear ? row.failure : BatchExportJournal::classify(failure));
                return failure;
            }
        }
        return error;
    }
    int convert(Worker &engine, Export &output) {
        output.target = {rows[cursor].path, binding(rows[cursor]), rows[cursor].previous};
        output.before_publish = [this, &output] {
            auto &row = rows[cursor];
            row.temporary = output.temporary;
            row.staged = output.staged;
            row.proof = output.proof;
            row.state = Row::Staged;
            return checkpoint(&output.checkpoint_unchanged);
        };
        if (pages) return engine.save(output);
        Worker::Job input;
        input.generation = output.generation;
        input.document = std::make_shared<Document>();
        auto &doc = *input.document;
        doc.collection = sources;
        doc.position = cursor;
        doc.path = (*sources)[cursor].path;
        output.document = input.document;
        if (originals) {
            const auto &entry = (*sources)[cursor];
            File source(entry.path, 0, entry.base.get());
            if (!doc.expected.capture(source.fd) || !entry.accepts(doc.expected) || !doc.matches_path()) return EAGAIN;
            output.displayed = doc.expected;
            output.proof.length = doc.expected.info.st_size;
            output.copy_fd = source.fd;
            return engine.save(output);
        }
        if (!engine.decode(input)) {
            output.conflict = input.error;
            return input.conflict ? EAGAIN : EIO;
        }
        auto source = doc.original.oriented_size();
        if (!(source == rows[cursor].source)) return EAGAIN;
        output.frame = output_frame(rows[cursor], source);
        if (!output.frame.valid(source)) return EINVAL;
        const auto &scale = output.frame.resize;
        if (!(scale == Frame::original(source).resize)) {
            auto scaled = std::make_shared<ImagePixels>();
            if (int error = resample(doc.original, scale.size, scale.nearest, *scaled, engine.generation,
                                     input.generation, scale.source))
                return error;
            output.resized = std::move(scaled);
        }
        return engine.save(output);
    }
    void advance() {
        while (cursor < rows.size() && !rows[cursor].ready) ++cursor;
        progress->set_value(float(cursor) / rows.size());
        if (cursor == rows.size()) return report(false);
        auto &row = rows[cursor];
        message->set_text(std::to_string(cursor + 1) + " / " + std::to_string(rows.size()) + "   " + row.path);
        list->set_selected(cursor);
        operation = Operation::ExportRow;
        auto job = std::make_shared<Export>();
        job->batch_step = [this](Worker &engine, Export &task) { return export_row(engine, task); };
        submit(std::move(job));
    }
    void receive() {
        eventfd_t count;
        while (eventfd_read(worker->fd, &count) < 0 && errno == EINTR) {}
        pthread_mutex_lock(&worker->mutex);
        auto job = std::move(worker->ready_export);
        pthread_mutex_unlock(&worker->mutex);
        if (!job) return;
        active.reset();
        resolve = -1;
        if (operation == Operation::FindLinks || operation == Operation::ApplyLinks) {
            if (operation == Operation::FindLinks && !job->error && !job->cancelled && !links.empty()) return show_links();
            links.clear();
            if (!journal_error) {
                destination->set_text(folder);
                report(false);
                if (operation == Operation::ApplyLinks && !job->error) return message->set_text(tr("Verified results relinked."));
                return message->set_text(job->error || job->cancelled ? tr("Relink stopped. Check folder and result versions.") :
                    tr("No lost completed results to relink here."));
            }
        }
        if (operation == Operation::PlanRecovery || operation == Operation::RecoverRow) return finish_recovery(*job);
        if (operation == Operation::Copy) return finish_results(job->cancelled ? ECANCELED : job->error);
        if (operation == Operation::Open || operation == Operation::Reveal || operation == Operation::List || operation == Operation::ReviewList)
            return finish_results(job->error);
        if (journal_error || ((operation == Operation::Load || operation == Operation::Forget || operation == Operation::Begin) && job->error)) {
            bool retry_plan = operation == Operation::Begin && job->checkpoint_unchanged &&
                              BatchExportJournal::classify(job->error) != Failure::Clear;
            blocked = !retry_plan;
            if (retry_plan) {
                journal_error = 0;
                preview = true;
                report(false);
            }
            if (running) report(true);
            controls();
            auto cause = BatchExportJournal::classify(job->error);
            return message->set_text(tr("Batch journal: ") + (journal.sync_pending ? tr("Sync unconfirmed") :
                cause == Failure::Clear ? viewer_error(job->error) : BatchExportJournal::describe(cause)) +
                (retry_plan ? tr(". Recheck space and retry.") : tr(". Reload record to retry.")));
        }
        if (operation == Operation::QueueUndo || operation == Operation::UndoRow) {
            if (operation == Operation::QueueUndo && job->error) return load_record();
            if (operation == Operation::UndoRow) {
                if (job->error) rows[cursor].result = job->cancelled ? tr("Cancelled") :
                    job->error == EAGAIN ? tr("Check file, folder or backup") : viewer_error(job->error);
                ++cursor;
            }
            if (job->cancelled) return report(true);
            return advance_undo();
        }
        if (operation == Operation::Forget || operation == Operation::Load) {
            if (operation == Operation::Forget || rows.empty()) {
                rows.clear();
                sources.reset();
                pages = requested_pages;
                if (pages) limit->set_text(pages->pattern);
                recipe.reset();
                individual = false;
                per_image->set_checked(false);
                preset = requested;
                if (preset) {
                    limit->set_text("");
                    pixels->set_checked(preset->frame.resize.nearest);
                }
                edits->set_checked(false);
                started = recorded = false;
                progress->set_value(0);
                select_sources(initial_selection);
                if (choices.empty()) message->set_text(tr("No saved batch. Open a collection to export images."));
                return;
            }
            recorded = started = true;
            destination->set_text(folder);
            limit->set_text(pages ? pages->pattern : longest ? std::to_string(longest) : "");
            pixels->set_checked(nearest);
            edits->set_checked(recipe.has_value());
            per_image->set_checked(individual);
            copies->set_checked(keep);
            replace_files->set_checked(overwrite);
            report(false);
            if (pages && !choices.empty()) message->set_text(tr("Saved pages loaded. Forget the record to use your new selection."));
            if (requested) message->set_text(tr("Saved batch loaded. Choose New group to use the selected preset."));
            return;
        }
        if (operation == Operation::Begin) {
            prior_rows.clear();
            recorded = started = running = true;
            if (job->cancelled) return report(true);
            return advance();
        }
        if (!running) {
            if (job->error || job->cancelled) {
                if (!prior_rows.empty()) {
                    preview = true;
                    for (auto &row : rows) row.ready = false;
                    estimate.clear();
                    log_estimate.clear();
                    report(false);
                    return message->set_text(job->cancelled ? tr("Cancelled. Discard redirect to restore the saved plan.") :
                        tr("Discard redirect or recheck: ") + viewer_error(job->error));
                }
                controls();
                return message->set_text(job->cancelled ? tr("Preview cancelled") :
                    job->error == EAGAIN ? tr("Output folder changed") : viewer_error(job->error));
            }
            preview = true;
            return report(false);
        }
        job->document.reset();
        job->resized.reset();
        job->batch_step = {};
        auto &row = rows[cursor];
        row.ready = false;
        if (row.state == Row::Sync) {
            row.conflict = bool(job->conflict);
            row.result = job->conflict ? job->conflict : tr("Published; sync unconfirmed");
        }
        else if (row.state == Row::Saved) row.result = tr("Saved");
        else if (row.state == Row::Staged) row.result = job->conflict ? job->conflict :
            job->error == EAGAIN ? tr("Source or destination changed") : tr("Check staged file");
        else if (job->cancelled) row.result = tr("Cancelled");
        else if (row.failure != Failure::Clear) row.result = tr("Not published");
        else if (job->conflict) row.result = job->conflict;
        else row.result = job->error == EAGAIN ? tr("Source or destination changed") : viewer_error(job->error);
        ++cursor;
        if (row.failure == Failure::Space || row.failure == Failure::Quota) {
            report(true);
            return message->set_text(BatchExportJournal::describe(row.failure) + tr(". Redirect unfinished items or free space and recheck."));
        }
        if (job->cancelled) return report(true);
        advance();
    }
    void report(bool stopped) {
        running = false;
        if (recipe) parameters->set_text(recipe->description());
        else describe_mode();
        capacity->set_text(preview ? estimate : "");
        log_capacity->set_text(preview ? log_estimate : "");
        size_t saved = 0, pending = 0, sync = 0, unfinished = 0, changed = 0;
        std::vector<ViewEntry> items;
        for (size_t i = 0; i < rows.size(); ++i) {
            auto &row = rows[i];
            if (stopped && row.ready) {
                row.ready = false;
                if (row.state != Row::Sync) row.result = tr("Not attempted");
            }
            if (row.undo) {
                auto label = row.undo == Row::Queued ? tr("Undo pending · ") + row.result :
                    row.previous ? tr("Previous version restored") : tr("New file removed");
                items.push_back({label + "   " + row.path, (*sources)[i].path, {}});
                continue;
            }
            if (row.confirmed()) ++saved;
            else if (row.state == Row::Sync && !row.conflict) ++sync;
            else if (!row.ready) ++unfinished;
            if (row.ready) ++pending;
            auto reason = row.failure == Failure::Clear ? std::string{} :
                BatchExportJournal::describe(row.failure) + " · ";
            Message dimensions;
            auto size = output_size(row, row.source);
            if (size.valid()) dimensions = " · " + std::to_string(size.width) + "×" + std::to_string(size.height);
            if (row.state != Row::Unpublished) dimensions += " · " + std::to_string(row.proof.length) + " B";
            else if (originals && row.ready) dimensions += " · " + std::to_string((*sources)[i].pinned.info.st_size) + " B";
            else if (size.valid()) dimensions += " · ≤" + std::to_string(size.png_bound()) + " B";
            if (individual && row.edit) {
                dimensions += " · ";
                dimensions += orientation_name(row.edit->transform);
                if (row.edit->cropped(row.source)) dimensions += tr(" · cropped");
                if (!(row.edit->resize == Frame::original(row.source).resize))
                    dimensions += row.edit->resize.nearest ? tr(" · nearest") : tr(" · smooth");
            }
            Message prefix = pages ? "#" + std::to_string(i + 1) + " · " + pages->range(i, sources->size()) + " · " : std::string{};
            if (!pages && row.state == Row::Saved)
                prefix = !row.previous ? tr("New · ") : row.backup.phase == ExportUndoJournal::Prepared ?
                    tr("Replaced · ") : tr("No backup · cannot undo · ");
            if (pages) {
                auto edits = std::count_if(sources->begin() + pages->first(i), sources->begin() + pages->end(i, sources->size()),
                                           [](const Entry &entry) { return bool(entry.edit); });
                if (edits) prefix += std::to_string(edits) + tr(" edited · ");
            }
            if (row.source_changed) {
                ++changed;
                prefix += tr("Source changed or missing · ");
            }
            auto source = (*sources)[pages ? pages->first(i) : i].path;
            auto mapping = row.path;
            if (!prior_rows.empty() && row.state == Row::Unpublished) {
                auto from = prior_rows[i].path;
                if (from.empty()) from = pages ? pages->name(i) : source;
                mapping = from.substr(from.rfind('/') + 1) + " → " + (row.path.empty() ? "—" : row.path.substr(row.path.rfind('/') + 1));
                source = from + " → " + row.path;
                prefix = tr("Pending · ") + prefix;
            } else if (row.state >= Row::Sync && !prior_rows.empty()) prefix = tr("Existing · ") + prefix;
            items.push_back({prefix + reason + row.result + "   " + mapping + dimensions, source, {}});
        }
        list->set_multiple(started);
        list->set_entries(std::move(items));
        controls();
        totals->set_text((pages ? "" : tr("Group ") + std::to_string(journal.index() + 1) + " · ") +
                         std::to_string(saved) + tr(" confirmed · ") + std::to_string(sync) + tr(" need sync · ") +
                         std::to_string(unfinished) +
                         tr(" failed/unfinished") + (preview ? " · " + std::to_string(pending) + tr(" ready") : "") +
                         (changed ? " · " + std::to_string(changed) + tr(" source issues") : ""));
        if (!preview) progress->set_value(float(saved) / rows.size());
        message->set_text(!started ? tr("Review output names before exporting.") : preview ?
            tr("Ctrl/Shift: select confirmed files or retry ready rows.") :
            (stopped ? tr("Stopped · ") : "") + tr("Ctrl/Shift: select confirmed outputs, then Copy files to paste in Szponter."));
        action->set_enabled(!blocked && (!preview || pending != 0));
        retry->set_enabled(!blocked && started && preview && pending != 0);
        if (preview && tight) message->set_text(tr("Space may be insufficient. Retry fewer rows or choose another folder."));
        else if (!prior_rows.empty()) message->set_text(tr("Apply redirects all pending names. Only ready items will be written."));
        else if (started && !preview && unfinished) message->set_text(tr("Redirect… chooses another folder for unfinished items. Verify batch to retry here."));
        if (!preview && has_queued()) message->set_text(tr("Undo incomplete. Retry undo rechecks pending files and backups."));
    }
};

struct ImageViewerWindow::SheetWindow final : ViewerWindow {
    std::shared_ptr<ViewList> list = std::make_shared<ViewList>();
    std::shared_ptr<ViewCheckBox> all = std::make_shared<ViewCheckBox>(tr("All images (off: Ctrl / Shift selection)"), true);
    std::shared_ptr<ViewLabel> preview = std::make_shared<ViewLabel>();
    std::shared_ptr<ViewButton> save = std::make_shared<ViewButton>(tr("Save as…"));
    std::shared_ptr<ViewButton> copy = std::make_shared<ViewButton>(tr("Copy page"));
    std::shared_ptr<TextBox> page_box = std::make_shared<TextBox>();
    size_t copy_page{};
    std::array<std::shared_ptr<TextBox>, 4> fields;
    BatchWindow::PagePlan plan;
    PngSheet &layout = plan.layout;
    size_t total;
    bool ready{};

    void refresh() {
        auto number = [](const std::string &text) {
            int n = 0;
            if (text.empty()) return -1;
            for (char c : text) {
                if (c < '0' || c > '9') return -1;
                n = n * 10 + (c - '0');
                if (n > PngSize::max_side) return -1;
            }
            return n;
        };
        layout.columns = number(fields[0]->text());
        layout.cell = number(fields[1]->text());
        layout.gap = number(fields[2]->text());
        plan.rows = number(fields[3]->text());
        size_t count = all->is_checked() ? total : list->selected_indices().size();
        bool paginate = !fields[3]->text().empty();
        int page_number = number(page_box->text());
        copy->set_enabled(false);
        save->set_text(paginate ? tr("Pages…") : tr("Save as…"));
        if (paginate && ready && count) {
            auto n = plan.count(count);
            save->set_enabled(n != 0);
            if (count > SheetPages::max_images) return preview->set_text(tr("Select at most 65536 images"));
            if (plan.rows > 0 && layout.columns > 0 && count > SheetPages::max_pages * plan.capacity())
                return preview->set_text(tr("More than 4096 pages. Increase rows or columns."));
            if (!n) return preview->set_text(tr("Invalid rows or page size (max 16384 px/side, 16 MP)"));
            if (page_number < 1 || size_t(page_number) > n)
                return preview->set_text(tr("Choose a page from 1 to ") + std::to_string(n) + tr(" to copy"));
            copy_page = page_number - 1;
            copy->set_enabled(true);
            auto details = [&](size_t page) {
                auto size = plan.dimensions(page, count);
                return plan.range(page, count) + ": " + std::to_string(size.width) + "×" + std::to_string(size.height);
            };
            return preview->set_text(tr("Page ") + std::to_string(page_number) + tr(" of ") + std::to_string(n) +
                                     tr(" · Images ") + details(copy_page) + " px");
        }
        auto size = layout.dimensions(count);
        save->set_enabled(ready && count <= 4096 && size.valid());
        copy_page = 0;
        copy->set_enabled(ready && count <= 4096 && size.valid() && page_number == 1);
        preview->set_text(!ready ? tr("Checking source versions…") : !count ? tr("Select at least one image") :
            count > 4096 ? tr("Enter rows per page for more than 4096 images") :
            !size.valid() ? tr("Invalid layout: max 16384 px per side and 16,777,216 pixels") :
            page_number != 1 ? tr("Single sheet: choose page 1 to copy") :
            std::to_string(count) + tr(" images · PNG ") + std::to_string(size.width) + " × " +
            std::to_string(size.height) + " px");
    }

    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) close();
    }

    SheetWindow(ImageViewerWindow &owner, std::shared_ptr<Files> files, size_t active, uint64_t ticket)
        : ViewerWindow(600, 470, tr("PNG contact sheet")), total(files->size()) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int w, int h = 32) {
            place_control(widget, x, y, w, h);
        };
        Message labels[] = {tr("Columns"), tr("Cell (px)"), tr("Gap (px)"), tr("Rows/page")};
        for (int i = 0; i < 4; ++i) {
            place(std::make_shared<ViewLabel>(labels[i]), 16 + i * 112, 8, 104);
            fields[i] = std::make_shared<TextBox>();
            fields[i]->set_text(i == 0 ? std::to_string(std::min<size_t>(4, total)) : i == 1 ? "192" :
                                i == 2 ? "8" : total > 80 ? "5" : "");
            place(fields[i], 16 + i * 112, 42, 100);
            fields[i]->on_text_changed.connect([this](const auto &) { refresh(); });
        }
        auto background = std::make_shared<ViewButton>(tr("Transparent"));
        place(std::make_shared<ViewLabel>(tr("Background")), 464, 8, 120);
        place(background, 464, 42, 120);
        background->on_click.connect([this, button = background.get()] {
            layout.background = layout.background == PngSheet::Transparent ? PngSheet::White :
                                layout.background == PngSheet::White ? PngSheet::Black : PngSheet::Transparent;
            button->set_text(layout.background == PngSheet::White ? tr("White") :
                             layout.background == PngSheet::Black ? tr("Black") : tr("Transparent"));
        });
        place(all, 16, 84, 568);
        place(list, 16, 120, 568, 206);
        std::vector<ViewEntry> items;
        for (size_t i = 0; i < total; ++i) {
            const auto &entry = (*files)[i];
            Message label = i == active ? tr("[Current] ") : "";
            if (entry.edit) {
                const auto *frame = entry.edit->selected();
                if (!frame) label += tr("[Invalid edits] ");
                else {
                    auto region = frame->region();
                    label += Preset{entry.edit->reference, *frame}.description() + " · " +
                             std::to_string(region.size.width) + "×" + std::to_string(region.size.height) + " — ";
                }
            }
            items.push_back({label + entry.path, entry.path, {}});
        }
        list->set_multiple(true);
        list->set_entries(std::move(items));
        list->set_selected(active < total ? int(active) : 0);
        list->on_selected.connect([this](int) { refresh(); });
        all->on_toggled.connect([this](bool) { refresh(); });
        place(std::make_shared<ViewLabel>(tr("Copy page no.")), 16, 330, 116);
        page_box->set_text("1");
        place(page_box, 134, 330, 72);
        page_box->on_text_changed.connect([this](const auto &) { refresh(); });
        place(std::make_shared<ViewLabel>(tr("Blank rows = one PNG · Keeps edits")), 220, 330, 364);
        place(preview, 16, 366, 568);
        auto cancel = std::make_shared<ViewButton>(tr("Cancel"));
        auto resume = std::make_shared<ViewButton>(tr("Resume saved pages…"));
        place(resume, 16, 418, 194);
        place(copy, 218, 418, 124);
        resume->on_click.connect([this, &owner] {
            close();
            owner.batch_window_ = std::make_shared<BatchWindow>(owner, Files{}, owner.directory_, 0,
                std::nullopt, false, BatchWindow::PagePlan{});
            owner.batch_window_->show();
        });
        place(cancel, 350, 418, 86);
        place(save, 444, 418, 140);
        cancel->on_click.connect([this] { close(); });
        auto start = [this, &owner, files, ticket, revision = owner.edit_generation_](bool copying) {
            if (!ready) return;
            if (!owner.current_ || ticket != owner.worker_->generation || owner.transforming() ||
                revision != owner.edit_generation_ || owner.exporting_ || owner.loading_ || owner.pasting_ ||
                owner.cropping_ || owner.comparison_ || owner.worker_->stopping)
                return preview->set_text(tr("Collection changed; reopen sheet options"));
            try {
                auto sources = std::make_shared<Files>();
                size_t first = 0, end = total, selected = 0;
                if (copying && !fields[3]->text().empty()) {
                    size_t count = all->is_checked() ? total : list->selected_indices().size();
                    if (copy_page >= plan.count(count)) return refresh();
                    first = plan.first(copy_page);
                    end = plan.end(copy_page, count);
                }
                for (size_t i = 0; i < total && selected < end; ++i) {
                    if (!all->is_checked() && !list->selected_indices().count(i)) continue;
                    if (selected++ < first) continue;
                    if (!(*files)[i].pinned.info.st_mode) {
                        preview->set_text(tr("Changed or unreadable: ") + owner.filename_only((*files)[i].path));
                        return;
                    }
                    if ((*files)[i].edit && !(*files)[i].edit->selected())
                        return preview->set_text(tr("Invalid edits for image ") + std::to_string(i + 1));
                    sources->push_back((*files)[i]);
                }
                if (copying) {
                    if (!layout.dimensions(sources->size()).valid()) return refresh();
                    close();
                    return owner.copy_image(sources, layout);
                }
                if (!fields[3]->text().empty()) {
                    if (!plan.count(sources->size())) return refresh();
                    auto folder = owner.directory_.empty() ? parent_path(sources->front().path) : owner.directory_;
                    owner.batch_window_ = std::make_shared<BatchWindow>(owner, std::move(*sources), folder, 0,
                        std::nullopt, false, plan);
                    close();
                    return owner.batch_window_->show();
                }
                if (!layout.dimensions(sources->size()).valid()) return refresh();
                close();
                owner.save_sheet(sources, layout, ticket);
            } catch (const std::bad_alloc &) { preview->set_text(tr("Not enough memory for selection")); }
        };
        save->on_click.connect([start] { start(false); });
        copy->on_click.connect([start] { start(true); });
        refresh();
    }
};

struct ImageViewerWindow::Transfer {
    uint64_t ticket{}, edit{};
    bool folder{};
    size_t active{SIZE_MAX};
    Files files;
    Handoff::Applications apps;
    std::string failed_path;
};

struct ImageViewerWindow::TransferWindow : ViewerWindow {
    std::shared_ptr<ViewList> list = std::make_shared<ViewList>();
    std::shared_ptr<ViewLabel> hint = std::make_shared<ViewLabel>(tr("Checking image versions…"));
    std::shared_ptr<ViewButton> action, secondary;
    bool reviewing{};
    TransferWindow(Message title, Message label, std::vector<ViewEntry> items, int selected, bool multiple)
        : ViewerWindow(620, 420, title) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int w, int h) {
            place_control(widget, x, y, w, h);
        };
        place(hint, 16, 8, 588, 32);
        place(list, 16, 46, 588, 308);
        list->set_multiple(multiple);
        list->set_entries(std::move(items));
        list->set_selected(selected);
        auto cancel = std::make_shared<ViewButton>(tr("Cancel"));
        place(cancel, 16, 370, 108, 34);
        cancel->on_click.connect([this] { close(); });
        action = std::make_shared<ViewButton>(label);
        place(action, 144, 370, 200, 34);
        if (multiple) {
            secondary = std::make_shared<ViewButton>(tr("Export current PNG first…"));
            place(secondary, 356, 370, 248, 34);
            secondary->set_enabled(false);
            action->set_enabled(false);
        }
    }
    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) close();
    }
    void show_paths(const ListExport &job, int selected) {
        std::vector<ViewEntry> items;
        for (size_t i = 0; i < job.files.size(); ++i) {
            Message tag = job.states[i] == Entry::Missing ? tr("[Missing] ") :
                              job.states[i] == Entry::Changed ? tr("[Changed] ") : tr("[Valid] ");
            auto name = job.files[i].path;
            if (job.base) {
                auto relative = job.base->relative(name);
                if (relative.empty()) tag = tr("[Outside base] ");
                else name = std::move(relative);
            }
            items.push_back({tag + name, {}, {}});
        }
        list->set_entries(std::move(items));
        list->set_selected(selected);
        hint->set_text(tr("Ctrl/Shift to select. Disk paths only; edits are not saved."));
        action->set_enabled(true);
        secondary->set_enabled(true);
    }
    struct Selection {
        size_t bytes{};
        Message counts;
        bool skip{};
    };
    Selection select_paths(ListExport &job, bool all) {
        size_t valid = 0, missing = 0, changed = 0, bytes = 0;
        job.include.assign(job.files.size(), false);
        for (size_t i = 0; i < job.files.size(); ++i) {
            if (!all && !list->selected_indices().count(i)) continue;
            if (job.states[i] == Entry::Missing) ++missing;
            else if (job.states[i] == Entry::Changed) ++changed;
            else {
                job.include[i] = true;
                ++valid;
                bytes += (job.base ? job.base->relative(job.files[i].path).size() : job.files[i].path.size()) + 1;
            }
        }
        auto counts = std::to_string(valid) + tr(" valid · ") + std::to_string(missing) + tr(" missing · ") +
                      std::to_string(changed) + tr(" changed");
        if (!valid) hint->set_text(counts + tr(" — select valid images."));
        else if (valid > CollectionInput::max_records || bytes > CollectionInput::max_bytes)
            hint->set_text(tr("Select fewer images (4096 paths / 512 KiB including NULs)."));
        else return {bytes, counts, missing || changed};
        return {};
    }
};

void ImageViewerWindow::BatchWindow::review_manifest(const std::shared_ptr<ListExport> &review) {
    manifest = std::make_shared<TransferWindow>(tr("Export confirmed image paths"), tr("Export selected…"),
                                                std::vector<ViewEntry>{}, -1, true);
    manifest->show_paths(*review, -1);
    auto valid = std::count(review->states.begin(), review->states.end(), Entry::Valid);
    manifest->hint->set_text(std::to_string(valid) + tr(" valid · ") +
        (review->base ? review->base->root() : tr("Absolute paths")));
    manifest->secondary->set_text(tr("Export all in order…"));
    auto select = [this, review](bool all) {
        if (active || (picker && picker->is_visible())) return;
        auto selection = manifest->select_paths(*review, all);
        if (!selection.bytes) return;
        manifest->hint->set_text(selection.counts + " · " + std::to_string(selection.bytes) + " B");
        picker = std::make_shared<ViewPicker>(tr("Export confirmed image paths"), true, "exports.files0", manifest.get(),
                                              std::vector<FilePicker::Filter>{{"NUL paths", {".files0"}}});
        picker->set_save_extension(".files0");
        picker->set_save_requirements({selection.bytes});
        picker->on_save().connect([this, review](const FilePicker::SaveTarget &target) {
            if (target.version) return manifest->hint->set_text(tr("Choose an unused name for the result list."));
            // Each retry gets its own publication phase, leaving the review and its marks intact.
            results = std::make_shared<ListExport>();
            results->base = review->base;
            results->files = review->files;
            results->include = review->include;
            results->target = target;
            operation = Operation::List;
            run_results();
            manifest->list->set_enabled(false);
            manifest->action->set_enabled(false);
            manifest->secondary->set_enabled(false);
            manifest->hint->set_text(tr("Checking selected file versions and checksums…"));
        });
        picker->on_close.connect([this] {
            if (!active) manifest->list->set_enabled(true);
        });
        manifest->list->set_enabled(false);
        picker->show();
    };
    manifest->action->on_click.connect([select] { select(false); });
    manifest->secondary->on_click.connect([select] { select(true); });
    manifest->set_close_guard([this] {
        if (active) interrupt();
        return !active && !(picker && picker->is_visible());
    });
    manifest->on_close.connect([this] { manifest_busy = false; controls(); });
    manifest->show();
    manifest_busy = true;
    controls();
}

void ImageViewerWindow::BatchWindow::finish_manifest(int error, const std::shared_ptr<ListExport> &job) {
    if (!error && operation == Operation::ReviewList) {
        review_manifest(job);
        return message->set_text(tr("Export confirmed image paths"));
    }
    if (job->phase == ListExport::Published) {
        manifest->close();
        if (error) return message->set_text(tr("List published; directory sync failed"));
        return message->set_text(std::to_string(std::count(job->include.begin(), job->include.end(), true)) +
                                 tr(" image paths exported to ") + job->target.path);
    }
    auto reason = job->base && !job->base->current() ? tr(PortableCollection::changed) :
                  error == EAGAIN ? tr("Source or target changed; review again") :
                  error == ECANCELED ? tr("List export cancelled") : viewer_error(error);
    message->set_text(reason);
    if (operation == Operation::List) {
        manifest->list->set_enabled(true);
        manifest->action->set_enabled(true);
        manifest->secondary->set_enabled(true);
        manifest->hint->set_text(reason);
    }
}

void ImageViewerWindow::choose_list_mode(const std::string &initial, std::function<void(Base)> proceed) {
    auto ticket = worker_ticket();
    confirm_->present(tr("NUL path list"), tr("Portable lists use paths relative to a folder you choose.\nAbsolute lists use the original paths."),
        tr("Choose base…"), [this, initial, proceed, ticket] {
            if (!session_current(ticket)) return;
            picker_ = std::make_shared<ViewPicker>(tr("Choose collection base folder"), false, initial, this);
            picker_->choose_directory().connect([this, proceed, ticket](const std::string &path, file_version_t token) {
                if (!session_current(ticket)) return (void)fail(path, tr("View changed; choose the list again"));
                auto base = std::make_shared<PortableCollection>();
                if (!base->pin(path, &token)) return (void)fail(path, tr(PortableCollection::changed));
                proceed(std::move(base));
            });
            picker_->show();
        }, tr("Absolute paths"), [this, proceed, ticket] { if (session_current(ticket)) proceed({}); });
}

void ImageViewerWindow::choose_list_import() {
    stop_slides();
    if (refresh_blocked() || !worker_available()) return;
    picker_ = std::make_shared<ViewPicker>(tr("Import NUL path list"), false, current_file_, this,
        std::vector<FilePicker::Filter>{{"NUL paths", {".files0"}}});
    picker_->set_multiple(true);
    picker_->on_paths.connect([this](const Collection &files) {
        if (files.empty()) return;
        CollectionInput input;
        for (const auto &file : files) input.sources.push_back({file, true});
        open_files0(std::move(input));
    });
    picker_->show();
}

int ImageViewerWindow::ListExport::inspect(const std::atomic<uint64_t> &generation) {
    for (auto &entry : files) {
        if (phase == Cancelled || generation != ticket) return ECANCELED;
        Snapshot named, parent;
        if (!absolute(entry.path) || entry.path.find('\0') != std::string::npos) return ENAMETOOLONG;
        auto state = entry.audit(named);
        if (base && !base->current()) return EAGAIN;
        if (base && state == Entry::Valid && !base->matches(entry.path, named.version)) state = Entry::Changed;
        if (state == Entry::Valid) {
            if (!parent.lookup(parent_path(entry.path), true)) state = Entry::Missing;
            else if (has_choice(entry) && !parent.matches_token(entry.parent)) state = Entry::Changed;
            else {
                entry.pinned = named;
                entry.version = named.token();
                entry.parent = parent.token();
            }
        }
        states.push_back(state);
    }
    return 0;
}

size_t ImageViewerWindow::collect_originals(Files &files) {
    auto active = image_cursor();
    if (current_->collection) {
        files = *current_->collection;
        files[active].pinned = displayed_;
    } else {
        // Keep a missing displayed file visible for review even after a folder rescan.
        for (size_t i = 0; i < image_count(); ++i) {
            Entry entry{};
            entry.path = image_path(i);
            size_t tile = i - first_tile_;
            if (tile < strip_.size() && strip_[tile].path == entry.path && strip_[tile].surface.pixman_image())
                entry.pinned = strip_[tile].version;
            files.push_back(std::move(entry));
        }
        if (active == files.size() || files[active].path != current_file_)
            files.insert(files.begin() + active, Entry{});
        files[active] = {{current_file_, displayed_.token(), current_->source_parent}, displayed_};
    }
    return active;
}

void ImageViewerWindow::choose_file_copy() try {
    stop_slides();
    if (refresh_blocked() || !worker_available()) return;
    if (!current_) return (void)fail(tr("Copy files"), tr("Open an image first"));
    auto options = std::make_shared<TransferWindow>(tr("Copy files · Ctrl+Shift+C"), tr("Copy originals"),
                                                    std::vector<ViewEntry>{}, -1, true);
    auto ui = options.get();
    auto job = std::make_shared<ListExport>();
    job->ticket = worker_ticket();
    auto ready = [this, job, edit = edit_generation_] {
        return session_current(job->ticket) && edit == edit_generation_ && current_ && !closing_ &&
               !loading_ && !pasting_ && !exporting_ && !transforming() && !cropping_ && !comparison_ &&
               !confirm_->is_visible() && !(picker_ && picker_->is_visible());
    };
    ui->secondary->set_text(tr("Copy current PNG with edits"));
    ui->secondary->set_enabled(true);
    ui->secondary->on_click.connect([this, ui, ready] {
        if (!ready()) return ui->hint->set_text(tr("Image changed or busy. Reopen Copy files."));
        ui->close();
        copy_image();
    });
    ui->on_close.connect([job] { job->cancel(); });
    if (current_->detached()) {
        ui->hint->set_text(tr("No original file. Copy the rendered PNG or save a PNG copy first."));
        ui->list->set_entries({{current_->clipboard_owner ? tr("[No file] Clipboard image") : tr("[No file] Recovered image"), {}, {}}});
        transfer_window_ = options;
        return options->show();
    }

    auto active = collect_originals(job->files);
    auto select = [this, job, ui, ready, weak = std::weak_ptr<TransferWindow>(options)] {
        if (!ready()) return ui->hint->set_text(tr("Image changed or busy. Reopen Copy files."));
        auto selected = ui->list->selected_indices();
        if (selected.empty()) return ui->hint->set_text(tr("Select at least one original file."));
        for (auto i : selected) {
            if (size_t(i) >= job->files.size() || job->states[i] != Entry::Valid || !job->files[i].version.filesystem)
                return ui->hint->set_text(tr("Deselect missing, changed or unversioned files first."));
        }
        auto result = std::make_shared<FileCopy>();
        dispatch([job, selected, result, engine = worker_.get()] {
            // ViewList supplies sorted indices, independent of Ctrl-click order.
            for (auto i : selected) {
                if (job->phase == ListExport::Cancelled || engine->generation != job->ticket) return ECANCELED;
                if (int error = result->add(job->files[i])) return error;
            }
            if (int error = result->encode()) return error;
            // Recheck the pinned versions after encoding, just before publishing.
            for (auto i : selected) {
                if (job->phase == ListExport::Cancelled || engine->generation != job->ticket) return ECANCELED;
                const auto &entry = job->files[i];
                Snapshot named;
                auto state = entry.audit(named);
                if (state != Entry::Valid) {
                    result->problem = (state == Entry::Missing ? tr("Missing: ") : tr("Changed: ")) + entry.path;
                    return EAGAIN;
                }
            }
            return 0;
        }, [this, weak, ready, result, count = selected.size()](int error) {
            auto window = weak.lock();
            if (!window || !window->is_visible()) return;
            window->list->set_enabled(true);
            window->action->set_enabled(true);
            window->secondary->set_enabled(true);
            if (!ready()) return window->hint->set_text(tr("Image changed or busy. Reopen Copy files."));
            if (error) return window->hint->set_text(result->problem.empty() ? viewer_error(error) : result->problem);
            auto message = tr("Copied originals: ") + std::to_string(count) + tr(" · Paste in Szponter");
            if (!publish_file_copy(*result, message)) return window->hint->set_text(tr("Cannot take ownership of the X11 clipboard."));
            window->close();
        });
        ui->list->set_enabled(false);
        ui->action->set_enabled(false);
        ui->secondary->set_enabled(false);
        ui->hint->set_text(tr("Checking selected originals…"));
    };
    ui->action->on_click.connect([ui, select] {
        try { select(); }
        catch (const std::bad_alloc &) { ui->hint->set_text(tr("Not enough memory to copy files.")); }
    });
    dispatch([job, engine = worker_.get()] { return job->inspect(engine->generation); },
        [job, options, active](int error) {
            if (!options->is_visible()) return;
            if (error) return options->hint->set_text(viewer_error(error));
            std::vector<ViewEntry> rows;
            for (size_t i = 0; i < job->files.size(); ++i) {
                const auto &entry = job->files[i];
                Message tag = job->states[i] == Entry::Missing ? tr("[Missing] ") :
                                  job->states[i] == Entry::Changed ? tr("[Changed] ") :
                                  !entry.version.filesystem ? tr("[Unversioned] ") : "";
                if (i == active) tag += tr("[Current] ");
                rows.push_back({tag + entry.path, {}, {}});
            }
            options->list->set_entries(std::move(rows));
            options->list->set_selected(active);
            options->hint->set_text(tr("Ctrl/Shift: select originals in list order. Only PNG includes edits."));
            options->action->set_enabled(true);
        });
    transfer_window_ = options;
    options->show();
} catch (const std::bad_alloc &) { fail(tr("Copy files"), tr("Not enough memory for image list")); }

void ImageViewerWindow::choose_list_export(Base base) try {
    stop_slides();
    if (refresh_blocked() || !worker_available()) return;
    if (!current_ || current_->detached()) return (void)fail(tr("Export NUL"), tr("Open a disk image first"));
    auto job = std::make_shared<ListExport>();
    job->base = std::move(base);
    job->ticket = worker_ticket();
    auto active = collect_originals(job->files);
    auto options = std::make_shared<TransferWindow>(tr("Export NUL path list"), tr("Export selected…"),
                                                    std::vector<ViewEntry>{}, -1, true);
    options->secondary->set_text(tr("Export all in order…"));
    auto select = [this, job, ui = options.get()](bool all) {
        if (!session_current(job->ticket) || loading_ || exporting_ || confirm_->is_visible() ||
            (picker_ && picker_->is_visible())) return ui->hint->set_text(tr("View changed or busy. Reopen export."));
        auto selection = ui->select_paths(*job, all);
        if (!selection.bytes) return;
        picker_ = std::make_shared<ViewPicker>(tr("Export NUL path list"), true, "images.files0", this,
                                               std::vector<FilePicker::Filter>{{"NUL paths", {".files0"}}});
        picker_->set_save_requirements({selection.bytes});
        picker_->on_save().connect([this, job, counts = selection.counts, skip = selection.skip](const auto &target) {
            if (!session_current(job->ticket)) return (void)fail(target.path, tr("View changed; export cancelled"));
            job->target = target;
            confirm_->present(target.version ? tr("Replace existing list?") : tr("Export disk paths?"),
                counts + (job->base ? tr(" · Base: ") + job->base->root() : "") + "\n" + target.path,
                skip ? tr("Skip & save") : target.version ? tr("Replace") : tr("Save"),
                [this, job] { write_list(job); });
        });
        ui->close();
        picker_->show();
    };
    options->action->on_click.connect([select] { select(false); });
    options->secondary->on_click.connect([select] { select(true); });
    options->reviewing = true;
    options->on_close.connect([ui = options.get(), job] { if (ui->reviewing) job->cancel(); });
    dispatch([job, engine = worker_.get()] { return job->inspect(engine->generation); },
        [job, options, active](int error) {
            options->reviewing = false;
            if (!options->is_visible()) return;
            if (error) return options->hint->set_text(error == EAGAIN ? tr(PortableCollection::changed) : viewer_error(error));
            options->show_paths(*job, active);
        });
    transfer_window_ = options;
    options->show();
} catch (const std::bad_alloc &) { fail(tr("Export NUL"), tr("Not enough memory for image list")); }

void ImageViewerWindow::write_list(const std::shared_ptr<ListExport> &job) try {
    if (!session_current(job->ticket) || writing_list_) return (void)fail(job->target.path, tr("View changed or busy"));
    dispatch([job, engine = worker_.get()] { return job->save(engine->generation); }, [this, job](int error) {
        writing_list_.reset();
        notice_.clear();
        if (error) return (void)fail(job->target.path, job->phase == ListExport::Published ?
            tr("List published; directory sync failed") : job->base && !job->base->current() ? tr(PortableCollection::changed) :
            error == EAGAIN ? tr("Source or target changed; review again") :
            error == EACCES ? tr("Choose a separate writable list file") :
            error == ECANCELED ? tr("List export cancelled") : viewer_error(error));
        notice_ = tr("Exported NUL list: ") + job->target.path;
        update();
    });
    writing_list_ = job;
    status_.clear();
    notice_ = tr("Saving paths… Esc to cancel");
    update();
} catch (const std::bad_alloc &) { fail(job->target.path, tr("Not enough memory for export")); }

bool ImageViewerWindow::transfer_current(const Transfer &request) const {
    return current_ && session_current(request.ticket) && request.edit == edit_generation_ &&
           !closing_ && !loading_ && !transforming() && !pasting_ && !cropping_ && !comparison_;
}

void ImageViewerWindow::choose_transfer(bool folder) try {
    stop_slides();
    if (refresh_blocked() || !worker_available()) return;
    if (!current_) return (void)fail(Message("SzpontView"), tr("Open an image first"));
    if (pending_sync_) return resolve_sync({});
    const bool detached = current_->detached();
    const size_t active = current_->collection ? current_->position : 0;
    auto files = std::make_shared<Files>();
    if (current_->collection) *files = *current_->collection;
    else files->resize(1);
    if (!detached) (*files)[active] = {{current_file_, displayed_.token(), current_->source_parent}, displayed_};
    std::vector<ViewEntry> items;
    for (size_t i = 0; i < files->size(); ++i)
        items.push_back({detached ? tr("Current image (no source file)") :
                         (i == active ? tr("[Current] ") : "") + (*files)[i].path, {}, {}});
    auto options = std::make_shared<TransferWindow>(folder ? tr("Show in folder") : tr("Open with"),
        folder ? tr("Show source folders") : tr("Open originals…"), std::move(items), active, true);
    auto select = [this, files, active, folder, ui = options.get(), ticket = worker_ticket(), edit = edit_generation_]
                  (bool export_png) {
        try {
            auto request = std::make_shared<Transfer>();
            request->ticket = ticket;
            request->edit = edit;
            request->folder = folder;
            if (!transfer_current(*request) || exporting_ || pending_sync_ || confirm_->is_visible() ||
                (picker_ && picker_->is_visible())) return ui->hint->set_text(tr("Image changed or busy. Reopen this dialog."));
            for (size_t i = 0; i < files->size(); ++i) {
                if (!ui->list->selected_indices().count(i)) continue;
                const auto &file = (*files)[i];
                if (export_png && i == active) request->active = request->files.size();
                else if (!file.pinned.info.st_mode)
                    return ui->hint->set_text(tr("Changed or unavailable: ") + filename_only(file.path));
                request->files.push_back(file);
            }
            if (request->files.empty() || (export_png && request->active == SIZE_MAX))
                return ui->hint->set_text(export_png ? tr("Select the current image to export it.") : tr("Select an image."));
            ui->close();
            if (export_png) choose_export({}, request);
            else send_transfer(request);
        } catch (const std::bad_alloc &) { fail(current_label(), tr("Not enough memory for selection")); }
    };
    options->action->on_click.connect([select] { select(false); });
    options->secondary->on_click.connect([select] { select(true); });
    pin_sources(files, worker_ticket(), *options, [options, detached, dirty = unsaved_](int error) {
        if (error) return options->hint->set_text(tr("Cannot verify selection. Reopen this dialog."));
        options->hint->set_text(detached ? tr("Export a PNG to continue.") : dirty ?
            tr("Unsaved edits: use disk originals or export the current image first.") :
            tr("Ctrl/Shift to select. Only the current image can be exported here."));
        options->action->set_enabled(!detached);
        options->secondary->set_enabled(true);
    });
    transfer_window_ = options;
    options->show();
} catch (const std::bad_alloc &) { fail(current_label(), tr("Not enough memory for selection")); }

void ImageViewerWindow::send_transfer(std::shared_ptr<Transfer> request, std::string app) try {
    if (!transfer_current(*request) || transfer_busy_ || exporting_)
        return (void)fail(current_label(), tr("Image changed or busy; select again"));
    const bool discover = !request->folder && app.empty();
    status_.clear();
    notice_ = discover ? tr("Finding compatible applications…") : tr("Opening selection…");
    dispatch([request, discover, app, engine = worker_.get()]() -> int {
        auto cancelled = [&] { return engine->generation != request->ticket; };
        Handoff::Input input;
        if (int error = input.prepare(request->files, cancelled)) return error;
        // Discovery and launch each get a fresh stream and a fresh audit:
        // the application chooser may have been open for an arbitrary time.
        for (const auto &entry : request->files) {
            if (cancelled()) return ECANCELED;
            Snapshot named;
            if (entry.audit(named) != Entry::Valid) {
                request->failed_path = entry.path;
                return Handoff::Stale;
            }
        }
        return Handoff::run(input, app, discover ? &request->apps : nullptr, cancelled);
    }, [this, request, discover](int error) {
        transfer_busy_ = false;
        notice_.clear();
        if (error) {
            fail(request->failed_path.empty() ? "xdg-open" : request->failed_path, Handoff::diagnosis(error));
        } else if (!discover) {
            notice_ = request->folder ? tr("Opened containing folders") : tr("Opened selection");
            update();
        } else if (!transfer_current(*request)) fail(current_label(), tr("Document changed; select again"));
        else if (request->apps.empty()) fail(tr("Open with"), tr("No other application supports the selection"));
        else {
            std::vector<ViewEntry> rows;
            for (const auto &[id, name] : request->apps) rows.push_back({name + "  ·  " + id, {}, {}});
            auto options = std::make_shared<TransferWindow>(tr("Open with"), tr("Open"), std::move(rows), 0, false);
            options->hint->set_text(tr("Choose an application for ") + std::to_string(request->files.size()) + tr(" image(s)"));
            options->action->on_click.connect([this, request, ui = options.get()] {
                int index = ui->list->selected();
                if (index < 0 || size_t(index) >= request->apps.size()) return;
                ui->close();
                send_transfer(request, std::next(request->apps.begin(), index)->first);
            });
            transfer_window_ = options;
            options->show();
            update();
        }
    });
    transfer_busy_ = true;
    update();
} catch (const std::bad_alloc &) { fail(current_label(), tr("Not enough memory to open selection")); }

void ImageViewerWindow::choose_sheet() try {
    stop_slides();
    if (refresh_blocked() || !worker_available() || (batch_window_ && batch_window_->is_visible())) return;
    if (pending_sync_) return resolve_sync({});
    if (!image_count()) {
        batch_window_ = std::make_shared<BatchWindow>(*this, Files{}, directory_, 0, std::nullopt, false, BatchWindow::PagePlan{});
        return batch_window_->show();
    }
    auto files = std::make_shared<Files>();
    const auto active = image_cursor();
    for (size_t i = 0; i < image_count(); ++i) {
        Entry entry{};
        if (current_->collection) entry = (*current_->collection)[i];
        else entry.path = image_path(i);
        auto slot = i - first_tile_;
        if (i == active && entry.path == current_file_) {
            entry.pinned = displayed_;
            const auto size = current_->original.oriented_size();
            const auto frame = painted_.frame();
            entry.edit = frame == Frame::original(size) ? nullptr : SessionEdit::snapshot(size, frame);
        } else if (slot < strip_.size() && strip_[slot].path == entry.path && strip_[slot].surface.pixman_image())
            entry.pinned = strip_[slot].version;
        files->push_back(std::move(entry));
    }
    auto ticket = worker_->generation.load();
    auto options = std::make_shared<SheetWindow>(*this, files,
        active < files->size() && (*files)[active].path == current_file_ ? active : SIZE_MAX, ticket);
    pin_sources(files, ticket, *options, [options](int error) {
        if (error) options->preview->set_text(tr("Cannot capture collection; reopen sheet options"));
        else { options->ready = true; options->refresh(); }
    });
    sheet_window_ = options;
    options->show();
} catch (const std::bad_alloc &) { fail(current_label(), tr("Not enough memory for contact sheet")); }

void ImageViewerWindow::pin_sources(std::shared_ptr<Files> files, uint64_t ticket, Window &window,
                                    std::function<void(int)> ready) {
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    window.on_close.connect([cancelled] { *cancelled = true; });
    dispatch([engine = worker_.get(), files, ticket, cancelled] {
        for (auto &entry : *files) {
            if (*cancelled || engine->generation != ticket) return ECANCELED;
            Snapshot named, parent;
            if (!absolute(entry.path) || !parent.lookup(parent_path(entry.path), true) || !named.lookup(entry.path) ||
                !parent.version.filesystem || !named.version.filesystem || !S_ISREG(named.info.st_mode) || !entry.accepts(named)) {
                entry.pinned = {};
                continue;
            }
            entry.pinned = named;
            entry.parent = parent.token();
            entry.version = named.token();
        }
        return 0;
    }, [ready = std::move(ready), cancelled](int error) {
        if (!*cancelled) ready(error);
    });
}

void ImageViewerWindow::save_sheet(std::shared_ptr<const Files> files, PngSheet layout,
                                   uint64_t ticket) try {
    if (refresh_blocked() || pending_sync_ || ticket != worker_->generation)
        return (void)fail(current_label(), tr("Collection changed; reopen sheet options"));
    auto job = std::make_shared<Export>();
    job->single = true;
    job->picker_title = tr("Save contact sheet");
    job->suggested = "contact-sheet.png";
    job->sheet = files;
    job->layout = layout;
    job->edit_generation = edit_generation_;
    job->generation = ticket;
    job->document = current_;
    job->displayed = displayed_;
    submit_export(job);
} catch (const std::bad_alloc &) { fail(current_label(), tr("Not enough memory for contact sheet")); }

struct ImageViewerWindow::PresetWindow final : ViewerWindow {
    using Catalog = std::vector<std::pair<std::string, Preset>>;
    using Profile = ProfileIO::ProfileFile;
    ImageViewerWindow &owner;
    const uint64_t ticket;
    const Preset current;
    const std::string profile = "szpontview-presets-" + std::to_string(getuid());
    Catalog catalog;
    std::string base;
    file_version_t version{};
    std::shared_ptr<FilePicker> picker;
    enum class Mode { Manage, Import, Export } mode = Mode::Manage;
    enum class Action { Include, Skip, Replace };
    struct Choice {
        std::string destination;
        int conflict = -1;
        Action action = Action::Include;
    };
    Catalog incoming;
    std::vector<Choice> choices;
    std::vector<std::shared_ptr<Widget>> management, review;
    std::shared_ptr<ViewButton> include = std::make_shared<ViewButton>(tr("Include"));
    std::shared_ptr<ViewButton> replace = std::make_shared<ViewButton>(tr("Replace"));
    std::shared_ptr<ViewButton> commit = std::make_shared<ViewButton>(tr("Import"));
    std::shared_ptr<ViewLabel> summary = std::make_shared<ViewLabel>();
    std::shared_ptr<TextBox> name = std::make_shared<TextBox>();
    std::shared_ptr<ViewList> list = std::make_shared<ViewList>();
    std::shared_ptr<ViewLabel> message = std::make_shared<ViewLabel>();
    std::shared_ptr<ViewButton> apply = std::make_shared<ViewButton>(tr("Apply to image"));
    std::shared_ptr<ViewButton> batch = std::make_shared<ViewButton>(tr("Batch PNG…"));
    std::shared_ptr<ViewButton> save = std::make_shared<ViewButton>(tr("Save current edits"));
    std::shared_ptr<ViewButton> remove = std::make_shared<ViewButton>(tr("Delete"));
    struct Confirmation { std::string key; bool erase; };
    std::optional<Confirmation> confirmation;

    static bool valid_name(const std::string &s) {
        return !s.empty() && s.size() <= 64 && s.front() != ' ' && s.back() != ' ' &&
               std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127 || c == '/'; });
    }
    static bool transfer(Catalog &items, std::string &bytes, bool reading) {
        BatchExportJournal::Codec io{bytes, reading};
        uint32_t magic = 0x31545653, count = items.size(); // SVT1
        if (!io.scalar(magic) || magic != 0x31545653 || !io.scalar(count) || count > 128) return false;
        if (reading) items.resize(count);
        std::set<std::string> names;
        for (auto &[key, preset] : items)
            if (!io.text(key, 64) || !valid_name(key) || !names.insert(key).second || !preset.transfer(io)) return false;
        return io.finish();
    }
    static bool snapshot(Profile &file, bool writing, std::string &bytes, file_version_t &token) {
        auto state = file.open_locked(writing);
        if (state == ProfileRead::Loaded) state = file.snapshot([&](int fd, const std::string &) {
            return !fversion(fd, &token) && token.filesystem && BatchExportJournal::read_bytes(fd, bytes, 32768);
        });
        return state == ProfileRead::Loaded || state == ProfileRead::Missing;
    }
    bool unchanged() {
        if (ticket == owner.worker_ticket() && owner.current_ && !owner.loading_ && !owner.pasting_ &&
            !owner.exporting_ && !owner.comparison_ && !owner.cropping_ && !owner.transforming() &&
            !owner.confirm_->is_visible() && owner.painted_.frame() == current.frame) return true;
        message->set_text(tr("Image changed or busy. Reopen Presets."));
        return false;
    }
    void change(bool erase) try {
        if (mode != Mode::Manage || picking() || !unchanged()) return;
        auto key = name->text();
        if (!valid_name(key)) return message->set_text(tr("Use 1–64 bytes, no slash, control characters or outer spaces."));
        auto next = catalog;
        auto found = std::find_if(next.begin(), next.end(), [&](const auto &item) { return item.first == key; });
        if (found == next.end()) {
            if (erase) return message->set_text(tr("Select the preset to delete."));
            if (next.size() >= 128) return message->set_text(tr("Delete a preset first (128 maximum)."));
            next.emplace_back(key, current);
        } else {
            if (!confirmation || confirmation->key != key || confirmation->erase != erase) {
                message->set_text((erase ? tr("Delete ") : tr("Replace ")) + key + tr("? Click again to confirm."));
                confirmation = Confirmation{key, erase};
                return;
            }
            if (erase) next.erase(found);
            else found->second = current;
        }
        confirmation.reset();
        publish(std::move(next), erase ? "" : key, erase ? tr("Preset deleted.") : tr("Preset saved for this account."));
    } catch (const std::bad_alloc &) { message->set_text(tr("Not enough memory to save presets.")); }

    void publish(Catalog next, const std::string &key, const Message &notice) {
        Profile file(profile);
        std::string actual, bytes, error;
        file_version_t observed{}, installed{};
        if (!snapshot(file, true, actual, observed) || !ViewerProfile::exact(version, observed) || actual != base)
            return message->set_text(tr("Preset file changed or unavailable. Reopen Presets."));
        if (!transfer(next, bytes, false)) return message->set_text(tr("Invalid preset data."));
        auto result = file.publish([&](FILE *out) {
            return fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
        }, {}, error, [&](int fd, const std::string &) {
            std::string check;
            return !fversion(fd, &installed) && installed.filesystem &&
                   BatchExportJournal::read_bytes(fd, check, 32768) && check == bytes;
        });
        if (result != ProfileSave::Saved) return message->set_text(result == ProfileSave::PublishedUnsynced ?
            tr("Published; sync unconfirmed. Reopen Presets.") : tr("Cannot confirm save. Reopen Presets."));
        catalog = std::move(next);
        base = std::move(bytes);
        version = installed;
        manage(key);
        message->set_text(notice);
    }

    bool busy{};
    std::shared_ptr<const std::string> prepared;
    bool picking() const { return busy || (picker && picker->is_visible()); }

    void manage(const std::string &key) {
        prepared.reset();
        mode = Mode::Manage;
        incoming.clear();
        choices.clear();
        for (auto &w : review) w->set_visible(false);
        for (auto &w : management) w->set_visible(true);
        refresh(key);
        set_focused_widget(list.get());
    }

    const Catalog &source() const { return mode == Mode::Import ? incoming : catalog; }

    void preview(Mode operation, Catalog items = {}) {
        confirmation.reset();
        const auto &rows = operation == Mode::Import ? items : catalog;
        std::vector<Choice> plan;
        std::set<std::string> reserved;
        for (auto &item : catalog) reserved.insert(item.first);
        // Reserve original names first, even for skipped rows. Changing one
        // decision must never silently rename another pending import.
        for (auto &item : rows) reserved.insert(item.first);
        for (auto &item : rows) {
            const auto &key = item.first;
            Choice choice{key};
            if (operation == Mode::Import) {
                auto match = std::find_if(catalog.begin(), catalog.end(), [&](auto &p) { return p.first == key; });
                if (match != catalog.end()) {
                    choice.conflict = match - catalog.begin();
                    for (unsigned n = 2; ; ++n) {
                        auto suffix = " (" + std::to_string(n) + ")";
                        size_t end = std::min(key.size(), 64 - suffix.size());
                        while (end && end < key.size() && (key[end] & 0xc0) == 0x80) --end;
                        choice.destination = (end ? key.substr(0, end) : "Preset") + suffix;
                        if (reserved.insert(choice.destination).second) break;
                    }
                }
            }
            plan.push_back(std::move(choice));
        }
        incoming = std::move(items);
        choices = std::move(plan);
        mode = operation;
        for (auto &w : management) w->set_visible(false);
        for (auto &w : review) w->set_visible(true);
        replace->set_visible(mode == Mode::Import);
        commit->set_text(mode == Mode::Import ? tr("Import") : tr("Save as…"));
        show_plan(0);
        set_focused_widget(list.get());
    }

    void show_plan(int selected) {
        std::vector<ViewEntry> entries;
        size_t count = 0, replacements = 0;
        for (size_t i = 0; i < choices.size(); ++i) {
            auto &choice = choices[i];
            auto &[key, preset] = source()[i];
            bool skip = choice.action == Action::Skip, overwrite = choice.action == Action::Replace;
            count += !skip;
            replacements += overwrite;
            Message label = skip ? tr("Skip") : overwrite ? tr("Replace") : choice.conflict >= 0 ? tr("Keep both") : tr("Include");
            entries.push_back({label + "   " + (skip || overwrite ? key : choice.destination),
                               preset.description(), {}});
        }
        bool full = mode == Mode::Import && catalog.size() + count - replacements > 128;
        summary->set_text((mode == Mode::Import ? tr("Import ") : tr("Export ")) + std::to_string(count) +
            tr(" of ") + std::to_string(choices.size()) + (full ? tr(" · Over 128 presets — skip or replace entries") :
            replacements ? tr(" · Replacing ") + std::to_string(replacements) : tr(" · Select a row to change its action")));
        commit->set_enabled(count && !full);
        list->set_entries(std::move(entries), true);
        list->set_selected(selected);
        select(selected);
    }

    void decide(Action action, bool all = false) try {
        int i = list->selected();
        if (picking() || i < 0 || size_t(i) >= choices.size()) return;
        prepared.reset();
        if (mode == Mode::Export) commit->set_text(tr("Export…"));
        if (all) {
            for (auto &c : choices) c.action = action;
        } else if (action != Action::Replace || choices[i].conflict >= 0) choices[i].action = action;
        show_plan(i);
    } catch (const std::bad_alloc &) { message->set_text(tr("Not enough memory for preview.")); }

    void load(const Collection &files) try {
        if (files.size() != 1) return message->set_text(tr("Select one SVT1 preset file."));
        const auto &choice = files.front();
        File file(choice.path, O_NOFOLLOW);
        Snapshot before, after;
        if (!before.capture(file.fd) || !S_ISREG(before.info.st_mode) || !before.matches_choice(choice) ||
            before.info.st_size < 12 || before.info.st_size > 32768)
            return message->set_text(tr("Unavailable, changed or invalid preset file (32 KiB maximum)."));
        // Portable copies need not have the private profile's UID or mode.
        std::string bytes(before.info.st_size, '\0');
        Catalog items;
        if (!ViewerProfile::read_bytes(file.fd, reinterpret_cast<unsigned char *>(bytes.data()), bytes.size()) ||
            !after.lookup(choice.path) || !before.matches(after) || !after.matches_choice(choice) ||
            !transfer(items, bytes, true) || items.empty())
            return message->set_text(tr("Empty, damaged or changed SVT1 file. Nothing imported."));
        preview(Mode::Import, std::move(items));
    } catch (const std::bad_alloc &) { message->set_text(tr("Not enough memory to preview presets.")); }

    static Message write_copy(const FilePicker::SaveTarget &target, const std::string &bytes, bool &retry) {
        if (target.version) return tr("Choose an unused file name for the preset copy.");
        auto folder = parent_path(target.path);
        ExportCapacity space(folder);
        space.original(bytes.size());
        if (space.insufficient()) return tr("No space left on device");
        File directory(folder, O_DIRECTORY | O_NOFOLLOW);
        file_version_t parent{}, staged{};
        uint64_t nonce;
        if (!target.parent.filesystem || fversion(directory.fd, &parent) || !ViewerProfile::same(parent, target.parent) ||
            getentropy(&nonce, sizeof nonce)) return tr("Cannot verify export directory.");
        auto leaf = ".sv-presets-" + std::to_string(nonce);
        auto temporary = folder + (folder == "/" ? "" : "/") + leaf;
        if (temporary == target.path || temporary.size() >= 256 || target.path.size() >= 256)
            return tr("Choose a shorter file path.");
        int fd = openat(directory.fd, leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return errno == ENOSPC ? tr("No space left on device") : tr("Cannot stage preset copy.");
        size_t at = 0;
        while (at < bytes.size()) {
            auto n = write(fd, bytes.data() + at, bytes.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            at += n;
        }
        bool synced = at == bytes.size() && !fsync(fd);
        int cause = synced ? 0 : errno;
        bool known = !fversion(fd, &staged) && staged.filesystem;
        int closed = ::close(fd);
        if (closed && !cause) cause = errno;
        auto epoch = szpont_tree_epoch();
        if (!synced || !known || closed || fversion(directory.fd, &parent) || !ViewerProfile::same(parent, target.parent) ||
            szpont_publish_sibling(temporary.c_str(), target.path.c_str(), &staged, nullptr, &parent, epoch)) {
            if (!cause) cause = errno;
            retry = known && !szpont_publish_file(temporary.c_str(), nullptr, 0, &staged, nullptr);
            if (retry && SingleExportJournal::storage_error(cause, 0))
                return cause == ENOSPC ? tr("No space left on device") : tr("Disk quota exceeded");
            return tr("Cannot confirm export. Check destination and available space.");
        }
        retry = false;
        return fsync(directory.fd) ? tr("Preset copy published; directory sync unconfirmed.") : Message{};
    }

    void choose_file(bool exporting) try {
        if (picking()) return;
        confirmation.reset();
        picker = std::make_shared<ViewPicker>(exporting ? tr("Export presets") : tr("Import presets"), exporting,
            exporting ? "presets.svt" : "", this, std::vector<FilePicker::Filter>{{"SVT1 presets", {".svt"}}});
        if (exporting) {
            picker->set_save_extension(".svt");
            picker->set_save_requirements({prepared->size()});
            picker->on_save().connect([this](const auto &target) {
                try {
                    struct Result { Message error{}; bool retry{true}; };
                    auto result = std::make_shared<Result>();
                    owner.dispatch([result, target, bytes = prepared, key = profile, expected = version] {
                        Profile file(key);
                        std::string data;
                        file_version_t token{};
                        if (!snapshot(file, false, data, token) || !ExportUndoJournal::same(token, expected)) return EAGAIN;
                        result->error = write_copy(target, *bytes, result->retry);
                        return 0;
                    }, [this, keep = owner.resize_options_, result](int error) {
                        busy = false;
                        if (error) return message->set_text(error == EAGAIN ? tr("Source changed; reload first") : viewer_error(error));
                        if (result->error && result->retry) {
                            commit->set_text(tr("Save as…"));
                            return message->set_text(result->error);
                        }
                        manage("");
                        message->set_text(result->error ? result->error : tr("Selected presets exported."));
                    });
                    busy = true;
                } catch (const std::bad_alloc &) { message->set_text(tr("Cannot confirm export. Check destination.")); }
            });
        } else {
            picker->set_multiple(true);
            picker->on_paths.connect([this](const Collection &files) { load(files); });
        }
        picker->show();
    } catch (const std::bad_alloc &) { message->set_text(tr("Not enough memory for file picker.")); }

    void finish_plan() try {
        if (picking() || mode == Mode::Manage) return;
        if (prepared) return choose_file(true);
        Catalog next;
        if (mode == Mode::Import) next = catalog;
        std::string first;
        for (size_t i = 0; i < choices.size(); ++i) {
            const auto &c = choices[i];
            if (c.action == Action::Skip) continue;
            auto &[key, preset] = source()[i];
            if (c.action == Action::Replace) next.at(c.conflict).second = preset;
            else next.emplace_back(c.destination, preset);
            if (first.empty()) first = c.action == Action::Replace ? key : c.destination;
        }
        if (first.empty() || next.size() > 128) return message->set_text(tr("Select presets within the 128-entry limit."));
        if (mode == Mode::Import) return publish(std::move(next), first, tr("Imported. Choose Apply to image or Batch PNG."));
        auto bytes = std::make_shared<std::string>();
        owner.dispatch([next = std::move(next), bytes]() mutable {
            return transfer(next, *bytes, false) ? 0 : EINVAL;
        }, [this, keep = owner.resize_options_, bytes](int error) {
            busy = false;
            if (error) return message->set_text(tr("Invalid preset data."));
            prepared = bytes;
            choose_file(true);
        });
        busy = true;
    } catch (const std::bad_alloc &) { message->set_text(tr("Not enough memory to transfer presets.")); }

    void select(int index) {
        confirmation.reset();
        if (mode != Mode::Manage) {
            if (index < 0 || size_t(index) >= choices.size()) return;
            int conflict = choices[index].conflict;
            include->set_text(conflict >= 0 ? tr("Keep both") : tr("Include"));
            replace->set_enabled(conflict >= 0);
            message->set_text(conflict >= 0 ? tr("Existing: ") + catalog[conflict].second.description() :
                              tr("Selected: ") + source()[index].first);
            return;
        }
        bool selected = index >= 0 && size_t(index) < catalog.size();
        name->set_text(selected ? catalog[index].first : "");
        remove->set_enabled(selected);
        batch->set_enabled(selected);
        apply->set_enabled(selected && catalog[index].second.resolve(current.reference).valid(current.reference));
        message->set_text(tr("Apply replaces the current edits in one undo step. Batch uses disk originals."));
    }
    void refresh(const std::string &key) {
        std::vector<ViewEntry> entries;
        int selected = -1;
        for (auto &[title, preset] : catalog) {
            if (title == key) selected = entries.size();
            auto frame = preset.resolve(current.reference);
            Message result = tr("Crop outside current image");
            if (frame.valid(current.reference)) {
                auto size = frame.region().size;
                result = std::to_string(size.width) + "×" + std::to_string(size.height) + " px";
            }
            entries.push_back({result + "   " + title, preset.description(), {}});
        }
        list->set_entries(std::move(entries));
        list->set_selected(selected);
        select(selected);
    }
    void use(bool collection) {
        if (picking() || mode != Mode::Manage) return;
        int i = list->selected();
        if (i < 0 || size_t(i) >= catalog.size() || !unchanged()) return;
        auto preset = catalog[i].second;
        if (collection && owner.batch_window_ && owner.batch_window_->is_visible())
            return message->set_text(tr("Close the active Batch PNG window before starting another batch."));
        auto next = preset.resolve(current.reference);
        if (!collection && !next.valid(current.reference)) return message->set_text(tr("Crop outside image."));
        close();
        if (collection) return owner.choose_batch(preset);
        if (next == current.frame) return;
        owner.view_.history.push(next);
        owner.view_.local = true;
        owner.view_.fit = true;
        owner.view_.pan_x = owner.view_.pan_y = 0;
        owner.is_dragging_ = false;
        owner.notice_.clear();
        owner.status_.clear();
        owner.request_render();
        owner.update();
    }
    explicit PresetWindow(ImageViewerWindow &viewer)
        : ViewerWindow(640, 394, tr("Transform presets")), owner(viewer), ticket(viewer.worker_ticket()),
          current{viewer.current_->original.oriented_size(), viewer.painted_.frame()} {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int w, int h = 32) {
            place_control(widget, x, y, w, h);
        };
        set_close_guard([this] { return !picking(); });
        auto title = std::make_shared<ViewLabel>(tr("Current: ") + current.description());
        auto caption = std::make_shared<ViewLabel>(tr("Name"));
        place(title, 14, 6, 612);
        place(caption, 14, 44, 58);
        place(name, 74, 44, 256);
        place(save, 340, 44, 182);
        place(remove, 532, 44, 94);
        place(list, 14, 86, 612, 206);
        place(message, 14, 298, 612);
        auto import_file = std::make_shared<ViewButton>(tr("Import…"));
        auto export_file = std::make_shared<ViewButton>(tr("Export…"));
        place(batch, 14, 344, 134);
        place(import_file, 156, 344, 100);
        place(export_file, 264, 344, 100);
        auto cancel = std::make_shared<ViewButton>(tr("Close"));
        place(cancel, 372, 344, 86);
        place(apply, 466, 344, 160);
        management = {title, caption, name, save, remove, batch, import_file, export_file, cancel, apply};
        auto all = std::make_shared<ViewButton>(tr("Include all"));
        auto none = std::make_shared<ViewButton>(tr("Skip all"));
        auto skip = std::make_shared<ViewButton>(tr("Skip"));
        auto back = std::make_shared<ViewButton>(tr("Back"));
        place(summary, 14, 6, 612);
        place(all, 14, 44, 126);
        place(none, 148, 44, 100);
        place(include, 266, 44, 130);
        place(skip, 404, 44, 92);
        place(replace, 504, 44, 122);
        place(back, 14, 344, 120);
        place(commit, 466, 344, 160);
        review = {summary, all, none, include, skip, replace, back, commit};
        for (auto &w : review) w->set_visible(false);
        all->on_click.connect([this] { decide(Action::Include, true); });
        none->on_click.connect([this] { decide(Action::Skip, true); });
        include->on_click.connect([this] { decide(Action::Include); });
        skip->on_click.connect([this] { decide(Action::Skip); });
        replace->on_click.connect([this] { decide(Action::Replace); });
        back->on_click.connect([this] { if (!picking()) manage(""); });
        commit->on_click.connect([this] { finish_plan(); });
        import_file->on_click.connect([this] { choose_file(false); });
        export_file->on_click.connect([this] {
            if (picking()) return;
            if (catalog.empty()) return message->set_text(tr("Save or import presets first."));
            try { preview(Mode::Export); }
            catch (const std::bad_alloc &) { message->set_text(tr("Not enough memory for preview.")); }
        });
        cancel->on_click.connect([this] { close(); });
        save->on_click.connect([this] { change(false); });
        remove->on_click.connect([this] { change(true); });
        apply->on_click.connect([this] { use(false); });
        batch->on_click.connect([this] { use(true); });
        name->on_text_changed.connect([this](const auto &) { confirmation.reset(); });
        list->on_selected.connect([this](int i) { select(i); });
        Profile file(profile);
        if (!snapshot(file, false, base, version) || (!base.empty() && !transfer(catalog, base, true))) {
            catalog.clear();
            select(-1);
            save->set_enabled(false);
            import_file->set_enabled(false);
            export_file->set_enabled(false);
            message->set_text(tr("Cannot read private presets. File left intact."));
            return;
        }
        refresh("");
        set_focused_widget(name.get());
    }
};

void ImageViewerWindow::choose_presets() try {
    stop_slides();
    if (refresh_blocked() || !worker_available()) return;
    if (!current_) return (void)fail(tr("Presets"), tr("Open an image first"));
    // Share the resize dialog's edit and navigation guards.
    resize_options_ = std::make_shared<PresetWindow>(*this);
    resize_options_->show();
} catch (const std::bad_alloc &) { fail(current_label(), tr("Not enough memory for presets")); }

void ImageViewerWindow::choose_batch(std::optional<Preset> preset, bool originals) try {
    stop_slides();
    if (refresh_blocked() || worker_->stopping || (batch_window_ && batch_window_->is_visible())) return;
    Files files;
    int selected = 0;
    if (current_ && current_->collection) {
        files = *current_->collection;
        selected = current_->position;
    } else {
        for (auto *path : folder_order_) {
            Entry entry{};
            entry.path = *path;
            if (current_ && *path == current_file_) {
                selected = files.size();
                entry.pinned = displayed_;
                entry.version = displayed_.token();
                entry.parent = current_->source_parent;
                if (!originals && !preset) entry.edit = collection_edit(painted_.history);
            }
            files.push_back(std::move(entry));
        }
    }
    auto destination = directory_;
    if (destination.empty() && size_t(selected) < files.size()) destination = parent_path(files[selected].path);
    batch_window_ = std::make_shared<BatchWindow>(*this, std::move(files), destination, selected, preset, originals);
    batch_window_->show();
} catch (const std::bad_alloc &) {
    fail(current_label(), tr("Not enough memory for batch export"));
}

void ImageViewerWindow::choose_resize() try {
    stop_slides();
    if (cropping_) return;
    if (resize_options_ && resize_options_->is_visible()) return;
    if (exporting_ || (picker_ && picker_->is_visible())) return;
    if (!current_ || loading_ || pasting_ || worker_->stopping || confirm_->is_visible()) return;
    if (transforming()) return;
    const auto initial = painted_.frame();
    const auto visible = initial.region().size;
    resize_options_ = std::make_shared<ResizeOptions>(visible, initial.resize.nearest,
        [this, ticket = worker_->generation.load(), initial](PngSize size, bool nearest, bool apply) {
            if (worker_->stopping || exporting_ || confirm_->is_visible() || (picker_ && picker_->is_visible())) return;
            if (ticket != worker_->generation || loading_ || pasting_ || !(initial == painted_.frame())) {
                fail(current_label(), tr("Image changed; choose the size again"));
                return;
            }
            previewing_ = !apply && size.valid();
            view_.history = painted_.history;
            notice_.clear();
            status_.clear();
            if (size.valid()) {
                auto next = initial;
                auto &scale = next.resize;
                if (!(size == initial.region().size)) {
                    if (next.crop) scale.source = scale.source.subset(*next.crop, scale.size);
                    next.crop.reset();
                    scale.size = size.oriented(initial.transform);
                }
                scale.nearest = nearest && !(scale.size == current_->original.oriented_size() &&
                                             scale.source == SourceWindow::full(scale.size));
                if (!next.valid(current_->original.oriented_size())) {
                    previewing_ = false;
                    notice_ = tr("Crop too small to resize");
                } else if (!(next == initial)) {
                    view_.history.push(next);
                    if (apply) view_.pan_x = view_.pan_y = 0;
                }
            }
            request_render();
            worker_->preview.reset();
            update();
        });
    resize_options_->on_close.connect([this] {
        if (!previewing_) return;
        previewing_ = false;
        worker_->preview.reset();
        view_.history = painted_.history;
        request_render();
        update();
    });
    resize_options_->show();
} catch (const std::bad_alloc &) {
    fail(current_label(), tr("Not enough memory to resize image"));
}

void ImageViewerWindow::scan_png() {
    auto count = std::make_shared<unsigned>(0);
    dispatch([count] {
        for (unsigned i = 0; i < SingleExportJournal::slots; ++i)
            if (SingleExportJournal::present(i)) ++*count;
        return 0;
    }, [this, count](int error) {
        if (!error) png_count_ = *count;
        recovery_button_->set_text(png_count_ ? tr("PNG log") + " · " + std::to_string(png_count_) : tr("PNG log"));
        update();
    });
}

void ImageViewerWindow::review_png(unsigned first) {
    auto job = std::make_shared<Export>();
    dispatch([job, first] {
        auto &record = job->journal;
        auto end = first < SingleExportJournal::first_undo ? SingleExportJournal::first_undo : SingleExportJournal::slots;
        for (unsigned i = first; i < end; ++i) {
            if (!SingleExportJournal::present(i)) continue;
            record.slot = i;
            SingleExportJournal::Profile lock(SingleExportJournal::name(i));
            std::string bytes;
            if (!record.load(lock, bytes) || !job->transfer(bytes, true)) {
                job->undo = {};
                return EIO;
            }
            if (job->undo.phase) {
                File backup(ExportUndoJournal::path(i), O_NOFOLLOW);
                // A crash after syncing the payload but before promoting the
                // intent leaves only its length and CRC in the record.
                if (job->undo.phase == ExportUndoJournal::Preparing && backup.fd >= 0)
                    fversion(backup.fd, &job->undo.payload);
                job->backup_valid = job->undo.verified(backup.fd, job->cancelled) && job->undo.current(i);
                if (!job->backup_valid && job->undo.phase == ExportUndoJournal::Preparing) job->undo.payload = {};
                if (!job->backup_valid || job->undo.phase == ExportUndoJournal::Preparing) return EIO;
            }
            if (job->recipe) {
                job->rebuilding = true;
                job->single = true;
                job->recipe_size = bytes.size();
                if (job->target_changed() || job->check_sources()) return EIO;
                return 0;
            }
            job->directory = std::make_unique<File>(job->folder, O_DIRECTORY | O_NOFOLLOW);
            job->outcome = Export::Unknown;
            int error = job->reconcile(0, true);
            bool installed = job->outcome == Export::Published;
            if (!installed) job->outcome = Export::Unknown;
            File png(installed ? job->target.path : job->temporary, O_NOFOLLOW);
            if (!job->verified(png.fd)) return EIO;
            if (!error && !installed) return job->check_sources();
            return error;
        }
        return ENOENT;
    }, [this, job, first](int error) {
        checking_png_ = false;
        update();
        if (refresh_blocked()) return;
        if (error == ENOENT) {
            notice_ = first == SingleExportJournal::first_undo ? tr("No PNG replacements") :
                      first ? tr("End of PNG log") : tr("No interrupted PNG exports");
            scan_png();
            return;
        }
        if (job->journal.slot >= SingleExportJournal::first_undo) return review_backup(job, error);
        auto next = [this, job] {
            if (job->journal.slot + 1 == SingleExportJournal::first_undo) { notice_ = tr("End of PNG log"); update(); }
            else review_png(job->journal.slot + 1);
        };
        if (job->recipe || (error && error != EAGAIN)) {
            auto forget = [this, job] {
                confirm_->present(tr("Forget PNG record?"), tr("Only the record will be removed. Image files and snapshots stay on disk."),
                    tr("Forget"), [this, job] {
                        dispatch([job] {
                            SingleExportJournal::Profile lock(SingleExportJournal::name(job->journal.slot));
                            if (lock.open_locked(true) != ProfileRead::Loaded) return EIO;
                            return job->journal.retire();
                        }, [this](int failure) {
                            if (failure) fail(tr("PNG log"), tr("Record removal not confirmed"));
                            scan_png();
                        });
                    });
            };
            if (job->rebuilding && !error) {
                confirm_->present(tr("Unfinished contact sheet"), job->target.path + tr("\nCheck space and resume from pinned images?"),
                    tr("Recheck"), [this, job] {
                        if (refresh_blocked() || pending_sync_ || worker_->stopping) return;
                        job->document = current_;
                        job->displayed = displayed_;
                        job->edit_generation = edit_generation_;
                        job->generation = worker_->generation;
                        submit_export(job);
                    }, tr("Forget…"), forget);
            } else if (job->sheet && job->journal.version.filesystem)
                confirm_->present(tr("Unverified contact sheet"), job->target.path +
                    (job->recipe ? tr("\nSource or target changed. Files kept.") : tr("\nPNG missing, changed or incomplete. Files kept.")), tr("Next"), next, tr("Forget…"), forget);
            else if (job->journal.version.filesystem)
                confirm_->present(tr("Unverified PNG export"), tr("Files kept. Use Resume for unsaved edits."), tr("Next"), next, tr("Forget…"), forget);
            else confirm_->present(tr("Unreadable PNG record") + " #" + std::to_string(job->journal.slot + 1),
                                   tr("Files kept. Use Resume for unsaved edits."), tr("Next"), next);
            return;
        }
        auto options = [this, job, next] {
            confirm_->present(job->sheet && job->conflict ? tr("Contact sheet conflict") : tr("Recover PNG copy"),
                (job->conflict ? job->target.path + "\n" + job->conflict + "\n" : "") +
                tr("Choose an unused name or keep this record for later."),
                tr("Save as…"), [this, job] {
                    picker_ = std::make_shared<ViewPicker>(tr("Recover PNG"), true, "Recovered-copy.png", this,
                        std::vector<FilePicker::Filter>{{"PNG", {".png"}}});
                    picker_->set_save_extension(".png");
                    picker_->on_save().connect([this, job](const auto &target) {
                        if (target.version || target.path == job->target.path || target.path == job->temporary)
                            return (void)fail(target.path, tr("Choose an unused name for recovery"));
                        recover_png(job, target);
                    });
                    picker_->show();
                }, tr("Next"), next);
        };
        if (error || (!job->sheet && job->target.version && job->outcome != Export::Published)) return options();
        bool installed = job->outcome == Export::Published;
        Message description = job->target.path;
        if (job->comparison) description += tr("\nComparison · ") + std::to_string(job->composite.width) + " × " + std::to_string(job->composite.height);
        if (job->sheet) description += "\n" + std::to_string(job->sheet->size()) + tr(" images · ") +
            std::to_string(job->layout.columns) + tr(" columns");
        confirm_->present(job->sheet ? (installed ? tr("Published sheet · sync pending") : tr("Prepared contact sheet")) :
            (installed ? tr("Published PNG · verify and sync") : tr("Interrupted PNG export")),
            description + (installed ? tr("\nNo re-encoding needed.") : job->target.version ?
                tr("\nReplace the previously approved version?") : tr("\nPublish the verified image?")),
            installed ? tr("Sync") : tr("Finish"), [this, job] { recover_png(job); }, tr("More…"), options);
    });
    checking_png_ = true;
    update();
}

void ImageViewerWindow::review_backup(std::shared_ptr<Export> job, int error) {
    using Undo = ExportUndoJournal;
    auto next = [this, job] { review_png(job->journal.slot + 1); };
    if (!job->undo.phase || !job->journal.version.filesystem) {
        confirm_->present(tr("Unreadable PNG history") + " #" + std::to_string(job->journal.slot + 1),
                          tr("Files kept."), tr("Next"), next);
        return;
    }
    auto remove = [this, job] {
        confirm_->present(tr("Delete this backup?"), job->target.path + tr("\nRemove backup, record and any unpublished stage. Keep the destination."),
            tr("Delete"), [this, job] {
                checking_png_ = true;
                dispatch([job] {
                    SingleExportJournal::Profile lock(SingleExportJournal::name(job->journal.slot));
                    if (lock.open_locked(true) != ProfileRead::Loaded || !job->journal.current()) return EIO;
                    if (job->undo.phase != Undo::Complete && job->undo.phase != Undo::Restored) {
                        // Never remove a recreated stage or follow a moved folder.
                        auto epoch = szpont_tree_epoch();
                        Snapshot parent;
                        file_version_t named{};
                        if (parent.lookup(job->folder, true) && parent.matches_token(job->target.parent) &&
                            !szpont_lversion(job->temporary.c_str(), &named) && Undo::same(named, job->staged)) {
                            if (szpont_publish_sibling(job->temporary.c_str(), nullptr, &job->staged, nullptr,
                                                       &parent.version, epoch) || !sync_parent_directory(job->temporary)) return EIO;
                        }
                    }
                    return job->undo.discard(job->journal);
                }, [this](int failure) {
                    checking_png_ = false;
                    if (failure) fail(tr("PNG history"), tr("Backup removal not confirmed"));
                    else notice_ = tr("PNG backup deleted");
                    scan_png();
                });
            });
    };
    auto save_as = [this, job] {
        picker_ = std::make_shared<ViewPicker>(tr("Save previous image"), true, "Previous.png", this,
            std::vector<FilePicker::Filter>{{"PNG", {".png"}}});
        picker_->set_save_extension(".png");
        picker_->on_save().connect([this, job](const auto &target) {
            if (target.version || target.path == job->target.path || target.path == job->temporary)
                return (void)fail(target.path, tr("Choose an unused name for recovery"));
            restore_backup(job, target);
        });
        picker_->show();
    };
    auto options = [this, job, remove, save_as] {
        confirm_->present(tr("Previous version"), job->target.path + "\n" + std::to_string(job->undo.previous.length) +
            tr(" bytes · save to an unused name"), tr("Save as…"), save_as, tr("Delete…"), remove);
    };
    auto phase = job->undo.phase;
    bool published = job->outcome == Export::Published;
    Message title = phase == Undo::Preparing ? tr("Backup preparation interrupted") :
                        phase == Undo::Restored ? tr("Undo completed") : phase == Undo::Complete ? tr("PNG replaced") :
                        phase == Undo::Restoring ? (published ? tr("Undo · sync pending") : tr("Undo prepared")) :
                        published ? tr("PNG published · sync pending") : tr("Replacement prepared");
    Message detail = job->target.path;
    if (!job->backup_valid) {
        confirm_->present(title, detail + tr("\nBackup missing or damaged."), tr("Next"), next, tr("Delete…"), remove);
        return;
    }
    if (error || phase == Undo::Restored || (phase == Undo::Complete && !published)) {
        if (phase == Undo::Complete) {
            confirm_->present(tr("Find moved PNG"), detail + tr("\nImage or folder changed. Choose the new folder to verify the result."),
                tr("Relink…"), [this, job] {
                    picker_ = std::make_shared<ViewPicker>(tr("Find completed PNG"), false, "/", this);
                    picker_->choose_directory().connect([this, job](const std::string &folder, file_version_t parent) {
                        relink_png(job, folder, parent, false);
                    });
                    picker_->show();
                }, tr("More…"), [this, detail, options, next] {
                    confirm_->present(tr("Previous image"), detail, tr("Backup…"), options, tr("Next"), next);
                });
            return;
        }
        if (phase != Undo::Preparing && phase != Undo::Restored) detail += tr("\nImage or folder changed. Direct recovery blocked.");
        confirm_->present(title, detail, tr("Backup…"), options, tr("Next"), next);
        return;
    }
    auto actions = [this, job, phase, published, options] {
        bool complete = phase == Undo::Complete;
        confirm_->present(complete ? tr("Undo replacement?") : published ? tr("Finish synchronization?") : tr("Finish publication?"),
            job->target.path + (complete ? tr("\nRestore the previous image over this export?") :
                published ? tr("\nVerify and sync without rewriting.") : tr("\nReplace only the previously approved version?")),
            complete ? tr("Restore") : published ? tr("Sync") : tr("Finish"), [this, job, complete] {
                if (complete) restore_backup(job);
                else recover_png(job);
            }, tr("Backup…"), options);
    };
    confirm_->present(title, detail, tr("Actions…"), [this, job, phase, actions] {
        if (phase != Undo::Complete) return actions();
        confirm_->present(tr("Verified PNG"), job->target.path, tr("View…"), [this, job] {
            confirm_->present(tr("Exported PNG"), job->target.path, tr("Open"), [this, job] { use_png(job, false); },
                              tr("Show in folder"), [this, job] { use_png(job, true); });
        }, tr("Undo / backup…"), actions);
    }, tr("Next"), next);
}

void ImageViewerWindow::use_png(std::shared_ptr<Export> job, bool reveal) {
    auto files = std::make_shared<Files>();
    checking_png_ = true;
    dispatch([job, files, reveal] {
        File png(job->target.path, O_NOFOLLOW);
        Snapshot pin;
        if (!job->journal.current() || !job->verified(png.fd) || !pin.capture(png.fd) || job->reconcile(0, true) ||
            job->outcome != Export::Published) return EAGAIN;
        files->push_back({{job->target.path, job->staged, job->target.parent}, pin});
        if (!reveal) return 0;
        Handoff::Input input;
        auto cancelled = [&] { return job->cancelled.load(); };
        if (int error = input.prepare(*files, cancelled)) return error;
        return Handoff::run(input, {}, nullptr, cancelled);
    }, [this, files, reveal](int error) {
        checking_png_ = false;
        update();
        if (error) { fail(tr("PNG result"), error == EAGAIN ? tr("Result changed") : Handoff::diagnosis(error)); return; }
        if (!reveal) start_open(files->front().path, files, 0, OpenMode::Next, 1);
    });
}

void ImageViewerWindow::relink_png(std::shared_ptr<Export> job, std::string folder, file_version_t parent, bool apply) {
    using Log = SingleExportJournal;
    auto match = std::make_shared<Log::Match>(Log::Match::Changed);
    checking_png_ = true;
    dispatch([job, folder, parent, apply, match] {
        Export moved;
        moved.journal.slot = job->journal.slot;
        Log::Profile lock(Log::name(moved.journal.slot));
        std::string original;
        if (!parent.filesystem || !moved.journal.load(lock, original) || !job->journal.current() ||
            !moved.transfer(original, true) || !moved.undo.can_relink(moved.journal)) return EAGAIN;
        moved.folder = folder;
        moved.target.parent = parent;
        moved.target.path = Log::relocated(folder, moved.target.path);
        moved.temporary = Log::relocated(folder, moved.temporary);
        *match = Log::candidate(moved.target.path, moved.temporary, moved.staged);
        if (*match != Log::Match::Verified) return EAGAIN;
        moved.directory = std::make_unique<File>(folder, O_DIRECTORY | O_NOFOLLOW);
        moved.outcome = Export::Published;
        File png(moved.target.path, O_NOFOLLOW);
        if (!moved.verified(png.fd) || moved.reconcile(0, true)) {
            *match = Log::Match::Changed;
            return EAGAIN;
        }
        if (!apply) return 0;
        std::string bytes;
        if (!moved.transfer(bytes, false)) return EINVAL;
        int error = moved.record_stage(lock, bytes, [&] {
            return moved.undo.can_relink(moved.journal) && !moved.reconcile(0, true);
        });
        if (error && !moved.checkpoint_unchanged && !job->journal.current() && moved.journal.current())
            moved.record_stage(lock, original);
        return error;
    }, [this, job, folder, parent, apply, match](int error) {
        checking_png_ = false;
        update();
        if (error) {
            fail(tr("Relink PNG"), *match == Log::Match::Verified ? tr("Journal update unconfirmed. Reopen PNG log. Backup kept.") :
                 Log::describe(*match));
        } else if (apply) review_png(job->journal.slot);
        else confirm_->present(tr("Verified PNG · relink?"), job->target.path + "\n→ " + Log::relocated(folder, job->target.path) +
            tr("\nUpdate the result and undo path only."), tr("Relink"), [this, job, folder, parent] {
                relink_png(job, folder, parent, true);
            });
    });
}

void ImageViewerWindow::restore_backup(std::shared_ptr<Export> job, std::optional<FilePicker::SaveTarget> copy) {
    checking_png_ = true;
    dispatch([this, job, copy] {
        if (!job->journal.current() || !job->undo.current(job->journal.slot)) return EAGAIN;
        File input(ExportUndoJournal::path(job->journal.slot), O_NOFOLLOW);
        if (!job->undo.verified(input.fd, job->cancelled)) return EIO;
        Export output;
        output.generation = worker_->generation.load();
        output.copy_fd = input.fd;
        output.proof = job->undo.previous;
        output.original = job->original;
        output.frame = job->frame;
        if (copy) output.target = *copy;
        else {
            File installed(job->target.path, O_NOFOLLOW);
            if (job->undo.phase != ExportUndoJournal::Complete || !job->verified(installed.fd)) return EAGAIN;
            // Reuse the exact exported token, never a fresh picker snapshot.
            // save() checkpoints the restore stage in this same locked slot.
            output.target = {job->target.path, job->target.parent, job->staged};
            output.confirmed = true;
            output.journal = job->journal;
            output.undo = job->undo;
            output.undo.phase = ExportUndoJournal::Restoring;
        }
        return worker_->save(output);
    }, [this, job, copy](int error) {
        checking_png_ = false;
        const auto &path = copy ? copy->path : job->target.path;
        if (error) fail(path, error == ENOSPC ? tr("No space for recovery") : tr("Recovery unconfirmed; check PNG log"));
        else notice_ = tr("Previous image restored: ") + filename_only(path);
        scan_png();
        update();
    });
}

void ImageViewerWindow::recover_png(std::shared_ptr<Export> job, std::optional<FilePicker::SaveTarget> copy) {
    job->snapshot = current_ && !job->sheet && !job->comparison && job->undo.phase != ExportUndoJournal::Restoring ? current_->recovery : nullptr;
    dispatch([this, job, copy] {
        // Only an exact checkpoint may become the saved baseline. A newer
        // generation, even in the same slot, remains independently recoverable.
        if (job->snapshot) {
            auto &r = *job->snapshot;
            auto &expected = job->checkpoint_version;
            auto actual = r.newest == Recovery::none ? file_version_t{} : r.files[r.newest].version;
            if (!job->lease || job->lease != r.lease || !expected.filesystem ||
                expected.filesystem != actual.filesystem || expected.inode != actual.inode ||
                expected.generation != actual.generation || expected.changes != actual.changes ||
                !r.attached()) job->snapshot.reset();
        }
        SingleExportJournal::Profile lock(SingleExportJournal::name(job->journal.slot));
        if (lock.open_locked(true) != ProfileRead::Loaded || !job->journal.current()) return EAGAIN;
        if (!copy) return job->resume(lock);
        File input(job->outcome == Export::Published ? job->target.path : job->temporary, O_NOFOLLOW);
        if (!job->verified(input.fd)) return EIO;
        Export output;
        output.target = *copy;
        output.generation = worker_->generation.load();
        output.copy_fd = input.fd;
        // An explicitly rescued copy is a standalone PNG, independent of
        // the collection that may have caused the original conflict.
        output.original = job->comparison ? job->composite : job->sheet ? job->layout.dimensions(job->sheet->size()) : job->original;
        output.frame = job->sheet || job->comparison ? Frame::original(output.original) : job->frame;
        output.edit_generation = job->edit_generation;
        output.lease = job->lease;
        output.checkpoint_version = job->checkpoint_version;
        output.proof = job->proof;
        if (int error = worker_->save(output)) return error;
        return job->journal.retire();
    }, [this, job, copy](int error) {
        checking_png_ = false;
        scan_png();
        if (error) fail(job->target.path, tr("PNG recovery unconfirmed; check PNG log and Resume"));
        else {
            if (job->snapshot && current_ && job->snapshot == current_->recovery && !pending_sync_ &&
                !exporting_ && !loading_ && !transforming() && edit_generation_ == job->edit_generation &&
                painted_.frame() == job->frame) {
                current_->saved_frame = job->frame;
                current_->recovered_unsaved = unsaved_ = false;
                checkpoint(true);
                update_title();
            }
            notice_ = (job->undo.phase == ExportUndoJournal::Restored ? tr("Previous image restored: ") : tr("PNG confirmed: ")) +
                      filename_only(copy ? copy->path : job->target.path);
        }
        update();
    });
    checking_png_ = true;
    update();
}

void ImageViewerWindow::choose_export(std::function<void()> proceed, std::shared_ptr<Transfer> transfer) try {
    if (comparison_ && !comparison_->exports.empty()) return;
    stop_slides();
    if (!current_ || cropping_ || loading_ || pasting_ || exporting_ || transforming() || worker_->stopping ||
        confirm_->is_visible() || (picker_ && picker_->is_visible()) ||
        (resize_options_ && resize_options_->is_visible())) return;
    if (pending_sync_) return retry_sync(std::move(proceed));
    std::optional<PngComparison> layout;
    if (comparison_ && comparison_->rebase && comparison_->raw_reference) return;
    if (comparison_ && !comparison_->rebase) {
        if (!comparison_->ready) return;
        layout = comparison_->layout;
        auto size = layout->dimensions(painted_.frame().region().size, comparison_->reference->original.oriented_size());
        if (!size.valid()) {
            confirm_->present(tr("Comparison too large"), tr("Maximum 16384 px per side and 16,777,216 pixels. Try a different layout or resize first."),
                              "OK", [this] { update(); });
            return;
        }
    }
    std::string name = current_->restored ? "Recovered" : current_->clipboard_owner ||
        (current_->collection && current_->collection->at(current_->position).clipboard_image()) ? "Clipboard" : current_file_;
    auto dot = name.rfind('.');
    if (dot != std::string::npos && dot > name.rfind('/') + 1) name.resize(dot);
    Message title = !layout ? tr("Save Copy as PNG") :
                        layout->mode == PngComparison::Beside ? tr("Save Side by side as PNG") :
                        layout->mode == PngComparison::Wipe ? tr("Save Wipe as PNG") : tr("Save Difference as PNG");
    if (transfer && !transfer_current(*transfer)) return (void)fail(current_label(), tr("Image changed; reopen PNG export"));
    auto job = std::make_shared<Export>();
    job->picker_title = title;
    job->suggested = name + (layout ? "-comparison.png" : "-copy.png");
    job->proceed = std::move(proceed);
    job->single = true;
    job->handoff = std::move(transfer);
    job->displayed = displayed_;
    job->generation = worker_->generation;
    job->edit_generation = edit_generation_;
    if (!layout) job->snapshot = current_->recovery;
    job->frame = painted_.frame();
    job->resized = current_->resized;
    job->document = current_;
    if (layout) {
        job->comparison = layout;
        job->reference = comparison_->reference;
        if (!job->pin_comparison())
            return export_failed(*job, tr("Source changed or selected as destination; choose a separate file"));
    }
    if ((comparison_ && comparison_->rebase) || (!current_->detached() && !current_->matches_path())) {
        confirm_->present(tr("Source changed"), tr("Save the displayed image to a new PNG file?"), tr("Save copy"), [this, job] {
            if (worker_->stopping || exporting_ || loading_ || transforming() ||
                job->generation != worker_->generation || job->document != current_) return;
            job->detached = true;
            submit_export(job);
        });
        return;
    }
    submit_export(job);
} catch (const std::bad_alloc &) {
    fail(current_label(), tr("Not enough memory for PNG export"));
}

void ImageViewerWindow::submit_export(const std::shared_ptr<Export> &job) {
    status_.clear();
    notice_.clear();
    controls_.back()->set_text(job->retry ? tr("Checking…") : job->clipboard ? tr("Cancel copy") : tr("Cancel export"));
    exporting_ = job;
    pthread_mutex_lock(&worker_->mutex);
    worker_->pending_export = job;
    pthread_cond_signal(&worker_->wake);
    pthread_mutex_unlock(&worker_->mutex);
    update();
}

void ImageViewerWindow::choose_wallpaper() {
    stop_slides();
    if (!worker_available() || refresh_blocked()) return;
    if (!current_) return (void)fail(tr("Wallpaper"), tr("Open an image first"));
    auto submit = [this, doc = current_, ticket = worker_ticket(), frame = painted_.frame()](bool original) {
        if (!session_current(ticket) || doc != current_ || !(painted_.frame() == frame) || exporting_ ||
            loading_ || transforming() || closing_) return;
        if (!doc->detached() && !doc->matches_path()) return (void)fail(tr("Wallpaper"), tr("Source changed; reload first"));
        auto job = std::make_shared<Export>();
        job->wallpaper = std::make_unique<WallpaperHandoff::Proposal>();
        job->document = doc;
        job->generation = ticket;
        job->frame = frame;
        job->resized = doc->resized;
        job->use_original = original;
        submit_export(job);
    };
    confirm_->present(tr("Set as wallpaper"), tr("Preview a private copy in Settings. Use current edits or the original image?"),
                      tr("Current edits"), [submit] { submit(false); }, tr("Original"), [submit] { submit(true); });
}

void ImageViewerWindow::copy_image(std::shared_ptr<const Files> sheet, PngSheet layout) try {
    stop_slides();
    if (!current_ || cropping_ || loading_ || exporting_ || pasting_ || transforming() || !worker_available() ||
        (comparison_ && (sheet || comparison_->rebase || !comparison_->exports.empty() || !comparison_->ready)) ||
        (resize_options_ && resize_options_->is_visible())) return;
    auto job = std::make_shared<Export>();
    job->clipboard = true;
    job->sheet = std::move(sheet);
    job->layout = layout;
    job->document = current_;
    job->generation = worker_->generation.load();
    job->edit_generation = edit_generation_;
    job->frame = painted_.frame();
    job->resized = current_->resized;
    if (comparison_) {
        // Use the displayed divider/background even if another preview is queued.
        job->comparison = comparison_->ready->composite.value_or(comparison_->layout);
        job->reference = comparison_->reference;
        job->displayed = displayed_;
        if (!job->pin_comparison()) return (void)fail(tr("Clipboard"), tr("Comparison source changed; reopen comparison"));
    } else if (!job->sheet) job->detached = current_->detached() || !current_->matches_path();
    submit_copy(job);
} catch (const std::bad_alloc &) {
    fail(tr("Clipboard"), tr("Not enough memory to copy image"));
}

void ImageViewerWindow::cancel_paste() {
    if (!pasting_) return;
    receiving_files_ = false;
    pasting_ = false;
    X11Backend::instance().cancel_pastes(this);
    update();
}

void ImageViewerWindow::paste_files() try {
    stop_slides();
    if (!current_ || !current_->collection) return (void)fail(tr("Clipboard"), tr("Open a collection first"));
    if (draft_.deferred) return (void)fail(tr("Clipboard"), tr("Resolve deferred recovery edits first"));
    if (refresh_blocked() || !worker_available() || pending_sync_ || pending_profile_ || profile_busy_)
        return (void)fail(tr("Clipboard"), tr("Collection busy; finish the current operation first"));
    auto list = std::make_shared<Import>();
    list->clipboard = std::make_unique<Import::Clipboard>();
    list->original = current_->collection;
    list->profile = profile_generation_;
    list->ticket = worker_ticket();
    status_.clear();
    notice_.clear();
    receiving_files_ = pasting_ = true;
    update();
    X11Backend::instance().paste_data(backend_handle(),
        {FileSelection::native, FileSelection::gnome, FileSelection::uris}, [this, list](auto data) {
            if (!receiving_files_) return;
            receiving_files_ = pasting_ = false;
            auto &clip = *list->clipboard;
            if (!data || !X11Backend::instance().selection_current(data->owner))
                return (void)fail(tr("Clipboard"), tr("File list unavailable, too large or selection changed"));
            if (!session_current(list->ticket) || !current_ || current_->collection != list->original ||
                list->profile != profile_generation_ || refresh_blocked() || profile_busy_ || pending_profile_ || pending_sync_)
                return (void)fail(tr("Clipboard"), tr("View changed; import again"));
            clip.data = std::move(*data);
            check_import(list);
        }, this);
} catch (const std::bad_alloc &) {
    cancel_paste();
    fail(tr("Clipboard"), tr("Not enough memory for file list"));
}

struct ImageViewerWindow::ClipboardReview final : ViewerWindow {
    ClipboardReview(ImageViewerWindow &viewer, const std::shared_ptr<Import> &list)
        : ViewerWindow(660, 440, tr("Import clipboard files")) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int w, int h = 32) {
            place_control(widget, x, y, w, h);
        };
        auto rows = std::make_shared<ViewList>();
        std::vector<ViewEntry> entries;
        for (const auto &row : list->input.records) {
            auto label = row.error.empty() ? tr("Add") : tr("Skip · ") + row.error;
            entries.push_back({label + " · " + viewer.filename_only(row.path), row.path, {}});
        }
        rows->set_entries(std::move(entries));
        place(std::make_shared<ViewLabel>(std::to_string(list->approved.size()) + tr(" available · ") +
            std::to_string(list->issues.size()) + tr(" skipped") +
            (list->clipboard->cut ? tr(" · Cut selection: no files will be moved") : "")), 12, 6, 636);
        place(rows, 12, 44, 636, 340);
        auto apply = std::make_shared<ViewButton>(tr("Append images"));
        apply->set_enabled(!list->approved.empty());
        apply->on_click.connect([this, &viewer, list] {
            close();
            viewer.append_files(list);
        });
        place(apply, 354, 396, 166);
        auto cancel = std::make_shared<ViewButton>(tr("Cancel"));
        cancel->on_click.connect([this] { close(); });
        place(cancel, 528, 396, 120);
        set_focused_widget(rows.get());
    }
    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) close();
    }
};

void ImageViewerWindow::review_files(const std::shared_ptr<Import> &list) {
    auto &clip = *list->clipboard;
    if (!X11Backend::instance().selection_current(clip.data.owner))
        return (void)fail(tr("Clipboard"), tr("Clipboard changed; import again"));
    if (!current_ || current_->collection != list->original || list->profile != profile_generation_ || refresh_blocked())
        return (void)fail(tr("Clipboard"), tr("View changed; import again"));
    list->ticket = worker_ticket();
    list->revision = worker_revision();
    library_window_ = std::make_shared<ClipboardReview>(*this, list);
    library_window_->show();
}

#include "ClipboardImages.hpp"

void ImageViewerWindow::append_files(const std::shared_ptr<Import> &list) try {
    auto current = [this, list] {
        const auto *clip = list->clipboard.get();
        return session_current(list->ticket) && worker_revision() == list->revision &&
               profile_generation_ == list->profile && current_ &&
               current_->collection == list->original && !draft_.deferred && !refresh_blocked() &&
               !profile_busy_ && !pending_profile_ && !pending_sync_ &&
               (!clip || X11Backend::instance().selection_current(clip->data.owner)) &&
               (!list->input.base || list->input.base->current());
    };
    Message title = list->clipboard ? tr("Clipboard") : tr("collection");
    Message changed = list->clipboard ? tr("View or clipboard changed; import again") : tr("View changed; choose the list again");
    if (!current() || list->approved.empty()) return (void)fail(title, changed);
    auto layout = capture_layout();
    layout->undo = std::make_shared<MergeLayout>(*layout);
    layout->dirty = true;
    dispatch([layout, list] {
        if (!list->source_current()) return EAGAIN;
        auto files = std::make_shared<Files>(*layout->files);
        for (const auto &entry : list->approved) {
            Snapshot named;
            if (entry.audit(named) != Entry::Valid) return EAGAIN;
            files->push_back(entry);
        }
        Session check;
        check.active = layout->active;
        std::string bytes;
        if (!check.encode(bytes, files.get())) return EFBIG;
        if (!list->source_current()) return EAGAIN;
        layout->files = std::move(files);
        return 0;
    }, [this, layout, current, title, changed, list](int error) {
        profile_busy_ = false;
        if (!current()) return (void)fail(title, changed);
        if (!error && !list->source_current()) error = EAGAIN;
        if (error) return (void)fail(title, error == EAGAIN ? tr("Source changed; review files again") :
            error == EFBIG ? tr("Cannot save combined collection within limits") : viewer_error(error));
        // The prefix is unchanged. Never reopen the canvas, even if its
        // backing file has since disappeared or been replaced.
        current_->collection = layout->files;
        finish_layout(*layout);
        checkpoint_collection();
        update_title();
        layout_strip(true);
    });
    profile_busy_ = true;
    update();
} catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to append files")); }

void ImageViewerWindow::paste_image(bool append) try {
    stop_slides();
    if (!worker_->started || worker_->stopping || exporting_ || loading_) return;
    if (append && (refresh_blocked() || pending_sync_ || pending_profile_ || profile_busy_)) return;
    cancel_paste();
    status_.clear();
    notice_.clear();
    pasting_ = true;
    update();
    X11Backend::instance().paste_data(backend_handle(), {X11Backend::png_format}, [this, append, ticket = worker_ticket()](auto data) {
        if (!pasting_) return;
        pasting_ = false;
        if (!data || !session_current(ticket) || !X11Backend::instance().selection_current(data->owner)) {
            fail(tr("Clipboard"), tr("PNG unavailable, too large or selection changed"));
            return;
        }
        if (append) return append_png(data->owner, std::move(data->bytes));
        start_open({}, nullptr, 0, OpenMode::Exact, 0, data->owner, std::move(data->bytes));
    }, this);
} catch (const std::bad_alloc &) {
    cancel_paste();
    fail(tr("Clipboard"), tr("Not enough memory to paste image"));
}

void ImageViewerWindow::confirm_discard(std::function<void()> proceed) {
    stop_slides();
    cropping_ = selecting_ = false;
    if (pending_sync_) return resolve_sync(std::move(proceed));
    if (collection_dirty_) {
        confirm_->present(tr("Leave unsaved collection edits?"), tr("Discard changes across the list, or save to Resume and stay here."),
                          tr("Discard"), std::move(proceed), tr("Save list"), [this] { save_collection(false); });
        return;
    }
    auto save = [this, proceed]() mutable { choose_export(std::move(proceed)); };
    confirm_->present(tr("Discard unsaved changes?"), tr("Save the current image as a PNG copy before continuing?"),
                      tr("Discard"), std::move(proceed), tr("Save PNG"), std::move(save));
}

void ImageViewerWindow::retry_sync(std::function<void()> proceed) {
    if (!pending_sync_ || exporting_ || loading_ || pasting_ || transforming() || worker_->stopping ||
        pending_sync_->document != current_ || pending_sync_->generation != worker_->generation) return;
    pending_sync_->proceed = std::move(proceed);
    pending_sync_->retry = true;
    pending_sync_->conflict.clear();
    submit_export(pending_sync_);
}

void ImageViewerWindow::resolve_sync(std::function<void()> proceed) {
    const auto &job = *pending_sync_;
    const bool unknown = job.outcome == Export::Unknown;
    Message message = unknown ? tr("Publication uncertain. Check again?") : tr("Folder sync failed. Retry without rewriting the PNG?");
    confirm_->present(unknown ? tr("PNG export unresolved") : job.conflict ? tr("PNG sync conflict") : tr("PNG published; sync pending"),
                      filename_only(job.target.path) + "\n" + (job.conflict ? job.conflict : message),
                      job.retry_label(), [this, proceed] { retry_sync(proceed); },
                      tr("Keep for later"), [this, proceed] {
                          pending_sync_.reset();
                          scan_png();
                          controls_.back()->set_text(comparison_ ? (comparison_->rebase ? tr("Save old PNG") : tr("Export pair…")) : tr("Save PNG copy"));
                          update_title();
                          if (!proceed) return;
                          if (unsaved_) confirm_discard(proceed);
                          else proceed();
                      });
}

void ImageViewerWindow::Export::review_failure() {
    if (!target_changed() && single && prepared) {
        if (SingleExportJournal::storage_error(error, 0)) {
            space_blocked = true;
            if (!sheet) space_preview = capacity().preview;
        } else if (error == EACCES || error == EPERM || error == EROFS) {
            conflict = tr("Choose a separate writable PNG file");
        } else if (publication_error || error == EAGAIN || error == EEXIST || error == ENOENT || error == ENOTDIR ||
                   error == EISDIR || error == ENAMETOOLONG) {
            conflict = tr("File or folder changed; copy not saved");
        }
    }
    destination_changed = bool(conflict);
}

void ImageViewerWindow::pick_prepared_png(const std::shared_ptr<Export> &job,
                                         std::function<void(const FilePicker::SaveTarget &)> accept) {
    if (job->pending() || pending_sync_ || exporting_ || worker_->stopping) return;
    bool initial = job->target.path.empty();
    picker_ = std::make_shared<ViewPicker>(initial ? job->picker_title : tr("Save PNG as"), true,
        initial ? job->suggested : job->target.path, this,
        std::vector<FilePicker::Filter>{{"PNG", {".png"}}});
    picker_->set_save_extension(".png");
    picker_->set_save_requirements({job->prepared->size()});
    picker_->on_save().connect([accept = std::move(accept), picker = picker_.get()](const auto &target) {
        picker->on_save().clear();
        accept(target);
    });
    picker_->show();
}

void ImageViewerWindow::review_export_space(const std::shared_ptr<Export> &job) {
    auto resume = [this, job](bool check, const FilePicker::SaveTarget *selection) {
        if (worker_->stopping || exporting_ || pending_sync_ || job->pending() || loading_ || transforming() ||
            job->generation != worker_->generation || job->document != current_ ||
            job->edit_generation != edit_generation_ || (!job->sheet && !(job->frame == painted_.frame())) ||
            (job->handoff && !transfer_current(*job->handoff)))
            return (void)fail(job->target.path, tr("Image changed; reopen PNG export"));
        if (selection) {
            auto reject = [&](Message reason) {
                job->target = *selection;
                job->destination_changed = true;
                job->conflict = reason;
                review_export_space(job);
            };
            if ((job->detached && (selection->version || selection->path == current_file_)) ||
                (!job->sheet && current_->restored && (selection->version || (current_->recovered_source &&
                 selection->path == current_->recovered_source->path))))
                return reject(tr("Choose a new file name for this copy"));
            for (const auto &input : job->inputs)
                if (selection->path == input.path) return reject(tr("Choose a separate PNG file"));
            job->confirmed = false;
            job->target = *selection;
        } else if (!check) job->confirmed = true;
        // Only a pre-publication failure can reach this panel. Keep the
        // frame, input pins, destination tokens and continuation intact.
        job->recheck = check;
        job->retry = false;
        job->publication_error = 0;
        job->checkpoint_unchanged = false;
        job->directory.reset();
        job->space_blocked = false;
        job->destination_changed = false;
        job->allocation = Export::Allocation::Png;
        job->undo = {};
        if (!job->sheet || !job->rebuilding) job->journal = {};
        job->temporary.clear();
        job->staged = {};
        job->proof = {};
        job->conflict.clear();
        job->outcome = Export::Preparing;
        submit_export(job);
    };
    auto name = filename_only(job->target.path);
    Message title = job->target.version ? tr("Replace ") + name + "?" : tr("Save ") + name + "?";
    if (job->error && !job->destination_changed) {
        title = job->allocation_label() + (job->error == ENOSPC ? tr(": no space") : tr(": quota exceeded"));
        fail(job->target.path, title);
    } else if (job->space_blocked) title = tr("Insufficient space for PNG export");
    auto choose = [this, resume, job] {
        pick_prepared_png(job, [resume](const auto &target) { resume(false, &target); });
    };
    if (job->target.path.empty()) return choose();
    if (job->destination_changed) {
        fail(job->target.path, job->conflict);
        confirm_->present(tr("PNG destination changed"), job->conflict, tr("Save as…"), choose);
    } else confirm_->present(title, job->space_preview,
        job->space_blocked ? tr("Recheck") : job->target.version ? tr("Replace") : tr("Save"),
        [resume, check = job->space_blocked] { resume(check, nullptr); }, tr("Save as…"), choose);
}

void ImageViewerWindow::export_failed(Export &job, const Message &reason) {
    fail(job.target.path.empty() ? job.suggested : job.target.path, reason);
    if (job.pending()) {
        controls_.back()->set_text(job.retry_label());
        update_title();
        return resolve_sync(std::exchange(job.proceed, {}));
    }
    if (job.sheet) {
        if (job.journal.version.filesystem) {
            confirm_->present(tr("Contact sheet paused"), reason + tr("\nPlan kept in PNG log."), tr("Recheck"),
                [this, slot = job.journal.slot] { review_png(slot); });
            return;
        }
        confirm_->present(tr("Contact sheet not saved"), status_, tr("Sheet options"), [this] { choose_sheet(); });
        return;
    }
    confirm_->present(tr("PNG not saved"), status_, tr("Save as…"),
                      [this, proceed = job.proceed, transfer = job.handoff]() mutable {
                          choose_export(std::move(proceed), std::move(transfer));
                      });
}

int ImageViewerWindow::Export::reconcile(int cause, bool inspect_only) {
    auto same = [](const file_version_t &a, const file_version_t &b) {
        return a.filesystem == b.filesystem && a.inode == b.inode &&
               a.generation == b.generation && a.changes == b.changes;
    };
    // Only ENOENT is evidence of absence. Recheck both names after opening
    // them, bracketed by the pinned directory's revision and path binding.
    auto read_leaf = [](const std::string &path, Snapshot &leaf) {
        File file(path, O_NOFOLLOW);
        if (file.fd < 0) return errno == ENOENT;
        return leaf.capture(file.fd) && leaf.version.filesystem &&
               S_ISREG(leaf.info.st_mode) && leaf.info.st_nlink == 1;
    };
    auto current = [&](const std::string &path, const Snapshot &leaf) {
        file_version_t version{};
        if (szpont_lversion(path.c_str(), &version)) return errno == ENOENT && !leaf.version.filesystem;
        return leaf.version.filesystem && same(version, leaf.version);
    };
    auto bound = [&](Snapshot &parent) {
        file_version_t location{};
        return parent.capture(directory->fd) && parent.matches_token(target.parent) &&
               !szpont_lversion(folder.c_str(), &location) && same(parent.version, location);
    };
    auto inspect = [&]() -> Outcome {
        auto epoch = szpont_tree_epoch();
        Snapshot start, end, stage, disk;
        if (!bound(start) || !read_leaf(temporary, stage)) return Unknown;
        // A collision may be an unreadable file, directory or FIFO. Do not
        // open it to abandon a failed rename: the intact, single-link stage
        // in the pinned directory proves that rename did not consume it.
        if (publication_error && inspect_only && outcome == Unknown && same(stage.version, staged)) {
            if (!current(temporary, stage) || !bound(end) || !same(start.version, end.version)) return Unknown;
            return NotPublished;
        }
        if (!read_leaf(target.path, disk) ||
            !current(temporary, stage) || !current(target.path, disk) || !bound(end) ||
            !same(start.version, end.version)) return Unknown;
        if (!stage.version.filesystem && same(disk.version, staged)) return Published;
        // Once publication is known, never downgrade it or remove a name
        // that may have been recreated during a later sync retry.
        if (outcome != Unknown || !same(stage.version, staged) ||
            (target.version ? !same(disk.version, *target.version) : disk.version.filesystem != 0))
            return Unknown;
        if (inspect_only || batch_step) return NotPublished;
        if (szpont_publish_sibling(temporary.c_str(), nullptr, &staged, nullptr, &end.version, epoch))
            return Unknown;
        return NotPublished;
    };
    conflict = tr("Export conflict: check the image, temporary file and folder");
    auto result = inspect();
    if (result == Unknown) return EAGAIN;
    outcome = result;
    if (inspect_only) {
        conflict.clear();
        return 0;
    }
    if (result == NotPublished) {
        conflict = tr("Image not published; destination unchanged");
        return cause;
    }
    conflict.clear();
    if (fsync(directory->fd)) return errno;
    if (inspect() == Published) return 0;
    conflict = tr("Published image or folder changed or unavailable");
    return EAGAIN;
}

int ImageViewerWindow::Export::resolve_publication_failure(int cause) {
    // A failed rename may already have installed the PNG. Remember the
    // failure across inconclusive inspections so Retry cannot rename again.
    publication_error = cause;
    if (int error = reconcile(0, true)) return error;
    if (outcome == Published) {
        publication_error = 0;
        return 0;
    }
    outcome = Unknown;
    if (undo.phase ? undo.discard(journal) : journal.retire()) return cause;
    if (sheet) { rebuilding = false; recipe_size = 0; }
    allocation = Allocation::Png;
    // The intent is retired. Failure to unlink a private stage (e.g. due
    // to lost write access) cannot turn this into a pending publication.
    outcome = NotPublished;
    auto epoch = szpont_tree_epoch();
    Snapshot parent;
    if (parent.capture(directory->fd) && parent.matches_token(target.parent))
        szpont_publish_sibling(temporary.c_str(), nullptr, &staged, nullptr, &parent.version, epoch);
    return cause;
}

// Called under the slot lock. A published file never enters the rename path,
// even if the original image or its checkpoint no longer exists.
int ImageViewerWindow::Export::resume(SingleExportJournal::Profile &lock) {
    conflict = tr("PNG recovery record changed");
    if (!journal.current()) return EAGAIN;
    // A checkpoint may have failed before the rename. If the destination
    // lost approval meanwhile, inspect and retire rather than publishing.
    if (single && !publication_error && outcome == Unknown &&
        (target.conflict() || (target.version && access(target.path.c_str(), W_OK))))
        publication_error = EAGAIN;
    if (publication_error) {
        if (int error = resolve_publication_failure(publication_error)) return error;
    }
    if (int error = reconcile(0, true)) return error;
    bool installed = outcome == Published;
    if (!installed) outcome = Unknown;
    if (single && (undo.phase || sheet) && !installed) {
        // An indeterminate checkpoint must be read back under the original
        // slot lock. An older Preparing record never authorizes publication.
        std::string bytes;
        if (!transfer(bytes, false) || lock.snapshot([&](int fd, const std::string &) {
                std::string persisted;
                file_version_t actual{};
                return journal.read_record(fd, actual, persisted) && ExportUndoJournal::same(actual, journal.version) &&
                       bytes == persisted;
            }) != ProfileRead::Loaded) {
            conflict = tr("Cannot confirm PNG backup checkpoint");
            return EAGAIN;
        }
    }
    File png(installed ? target.path : temporary, O_NOFOLLOW);
    conflict = tr("PNG missing, damaged or changed");
    if (!verified(png.fd)) return EIO;
    if (!installed) {
        if (target.version && !sheet) {
            conflict = tr("Replacement requires a verified backup");
            if (undo.phase != ExportUndoJournal::Prepared && undo.phase != ExportUndoJournal::Restoring) return EAGAIN;
            File backup(ExportUndoJournal::path(journal.slot), O_NOFOLLOW);
            if (!undo.verified(backup.fd, cancelled)) return EIO;
        }
        // A previous profile commit may have stopped at its directory barrier.
        if (!sync_parent_directory(SingleExportJournal::path(journal.slot)))
            return SingleExportJournal::storage_error(errno, EIO);
        auto epoch = szpont_tree_epoch();
        Snapshot parent;
        if (int error = check_sources()) return error;
        if (single && !sheet && document && !document->detached() && !detached && !document->matches_path()) {
            conflict = tr("PNG source changed");
            return EAGAIN;
        }
        conflict = tr("PNG destination or folder changed");
        if (!directory || !parent.capture(directory->fd) || !parent.matches_token(target.parent) ||
            !journal.current() || (undo.phase && !undo.current(journal.slot)) ||
            (target.version && access(target.path.c_str(), W_OK))) return EAGAIN;
        if (szpont_publish_sibling(temporary.c_str(), target.path.c_str(), &staged,
                                   target.version ? &*target.version : nullptr, &parent.version, epoch)) {
            int cause = errno;
            if (!single) return cause;
            if (int error = resolve_publication_failure(cause)) return error;
        }
        outcome = Published;
    }
    if (int error = reconcile()) return error;
    return finish(lock);
}

int ImageViewerWindow::Worker::compose(Export &job, ImagePixels &canvas) {
    if (int error = job.layout.create(canvas, job.sheet->size(), job.cancelled)) return error;
    for (size_t i = 0; i < job.sheet->size(); ++i) {
        if (job.cancelled || job.generation != generation) return ECANCELED;
        Job input;
        input.generation = job.generation;
        input.budget = job.cell_budget;
        input.document = std::make_shared<Document>();
        auto &doc = *input.document;
        doc.collection = job.sheet;
        doc.position = i;
        doc.path = (*job.sheet)[i].path;
        if (!decode(input)) {
            job.conflict = input.error;
            return input.conflict ? EAGAIN : EIO;
        }
        const auto size = doc.original.oriented_size();
        const auto &edit = (*job.sheet)[i].edit;
        auto frame = Frame::original(size);
        if (edit) {
            const auto *selected = edit->selected();
            if (!selected || !(size == edit->reference)) {
                job.conflict = tr("Sheet edit does not match source dimensions");
                return EAGAIN;
            }
            frame = *selected;
            const auto &scale = frame.resize;
            if (!(scale == Frame::original(size).resize)) {
                if (job.clipboard && 4ULL * (size.width * size.height + scale.size.width * scale.size.height) > job.cell_budget)
                    return ENOMEM;
                ImagePixels resized;
                if (int error = resample(doc.original, scale.size, scale.nearest, resized, generation,
                                         job.generation, scale.source)) return error;
                doc.original = std::move(resized);
            }
        }
        if (int error = job.layout.place(canvas, i, doc.original, frame.transform, frame.region(),
                                         job.cancelled)) return error;
    }
    return 0;
}

int ImageViewerWindow::Worker::save(Export &job) {
    auto cancelled = [&] { return job.cancelled.load() || job.generation != generation.load(); };
    if (cancelled()) return ECANCELED;
    const bool journaled = !job.batch_step && !job.clipboard && !job.wallpaper;
    std::unique_ptr<SingleExportJournal::Profile> lock;
    if (job.retry) {
        if (!journaled) return job.reconcile();
        lock = std::make_unique<SingleExportJournal::Profile>(SingleExportJournal::name(job.journal.slot));
        if (lock->open_locked(true) != ProfileRead::Loaded) return EIO;
        return job.resume(*lock);
    }
    const bool restoring = job.undo.phase == ExportUndoJournal::Restoring;
    if (restoring) {
        lock = std::make_unique<SingleExportJournal::Profile>(SingleExportJournal::name(job.journal.slot));
        if (lock->open_locked(true) != ProfileRead::Loaded || !job.journal.current() ||
            !job.undo.current(job.journal.slot)) return EAGAIN;
    }
    if (job.sheet) {
        job.original = job.layout.dimensions(job.sheet->size());
        job.frame = Frame::original(job.original);
    } else if (job.copy_fd < 0 && !job.rebuilding) {
        job.original = job.document->original.oriented_size();
        if (!job.frame.valid(job.original) || !(job.frame.resize.size == job.pixels().oriented_size())) return EINVAL;
    }
    const auto region = job.frame.region();
    if (job.comparison) {
        if (!job.reference || !job.reference->original.rgba) return EINVAL;
        job.composite = job.comparison->dimensions(region.size, job.reference->original.oriented_size());
        if (!job.composite.valid()) return EFBIG;
        if (int error = job.check_sources()) return error;
    }
    if (job.wallpaper) {
        auto frame = job.use_original ? Frame::original(job.original) : job.frame;
        auto size = frame.region().size;
        if (size.width > 8192 || size.height > 8192) return EFBIG;
        std::string png;
        const auto &pixels = job.use_original ? job.document->original : job.pixels();
        if (int error = encode_png(png, WallpaperHandoff::limit, pixels, frame.transform, frame.region(), job.cancelled))
            return error;
        return cancelled() ? ECANCELED : job.wallpaper->prepare(png, job.cancelled);
    }
    if (job.clipboard) {
        ImagePixels canvas;
        if (job.sheet) {
            if (int error = job.check_sources()) return error;
            if (int error = compose(job, canvas)) return error;
        }
        if (cancelled()) return ECANCELED;
        return encode_png(job.png, X11Backend::clipboard_limit, job.sheet ? canvas : job.pixels(),
                          job.frame.transform, region, job.cancelled, job.comparison ? &*job.comparison : nullptr,
                          job.reference ? &job.reference->original : nullptr);
    }
    if (job.copy_fd < 0 && !job.sheet && !job.detached && (job.single || job.frame.cropped(job.original)) &&
        !job.document->detached() && !job.document->matches_path()) {
        job.conflict = tr("PNG source changed");
        return EAGAIN;
    }
    if (journaled && !job.sheet && job.snapshot) {
        auto &record = *job.snapshot;
        if (record.newest == Recovery::none || record.files[record.newest].generation != job.edit_generation ||
            record.dirty || !record.attached() || (job.prepared && (record.lease != job.lease ||
            !ExportUndoJournal::same(record.files[record.newest].version, job.checkpoint_version)))) {
            job.conflict = tr("Retry the unsaved image snapshot with Resume first");
            return EIO;
        }
        job.lease = record.lease;
        job.checkpoint_version = record.files[record.newest].version;
    }
    if (job.single && !job.prepared) {
        ImagePixels canvas;
        if (job.sheet) {
            if (int error = job.check_sources()) return error;
            if (int error = compose(job, canvas)) return error;
        }
        int error = measure_png(job.prepared, job.comparison ? (32U << 20) : (80U << 20),
                               job.sheet ? canvas : job.pixels(), job.frame.transform, region, job.cancelled,
                               job.comparison ? &*job.comparison : nullptr,
                               job.reference ? &job.reference->original : nullptr);
        if (error == EFBIG && job.comparison) job.conflict = tr("Comparison PNG exceeds the viewer's 32 MiB limit");
        if (error) return error;
        if (int failure = job.check_sources()) return failure;
        if (job.target.path.empty()) return 0;
    }
    const auto &path = job.target.path;
    job.folder = parent_path(path);
    const auto &folder = job.folder;
    if (folder == clipboard_root()) return EACCES;
    if (job.single && !job.comparison && !job.sheet && job.document && job.document->collection &&
        job.document->collection->at(job.document->position).clipboard_image()) {
        for (const auto &entry : *job.document->collection)
            if (entry.path == path || (job.target.version && entry.pinned.matches_token(*job.target.version)))
                return EACCES;
    }
    if (job.target_changed()) {
        job.destination_changed = true;
        return EAGAIN;
    }
    job.directory = std::make_unique<File>(folder, O_DIRECTORY | O_NOFOLLOW);
    auto &directory = *job.directory;
    Snapshot parent, selected_parent;
    selected_parent.version = job.target.parent;
    if (!parent.capture(directory.fd) || !parent.same_object(selected_parent)) return EAGAIN;
    auto needs_review = [&] {
        auto space = job.capacity();
        job.space_preview = std::move(space.preview);
        job.space_blocked = space.blocked;
        return job.space_blocked || job.recheck || !job.confirmed;
    };
    if (job.single && !job.sheet && !job.target.version && needs_review()) return 0;
    if (job.target.version) {
        File file(path, O_NOFOLLOW);
        Snapshot current, selected;
        selected.version = *job.target.version;
        if (!current.capture(file.fd) || !current.same_object(selected) ||
            current.version.changes != selected.version.changes) return EAGAIN;
        auto reject_target = [&] {
            if (job.single) {
                job.destination_changed = true;
                job.conflict = tr("Choose a separate writable PNG file");
            }
            return EACCES;
        };
        if (!S_ISREG(current.info.st_mode) || current.info.st_nlink != 1 ||
            current.same_object(job.displayed) || access(path.c_str(), W_OK)) return reject_target();
        if (job.sheet) for (const auto &entry : *job.sheet)
            if (current.same_object(entry.pinned) || current.matches_token(entry.version)) return reject_target();
        for (const auto &entry : job.inputs) if (current.matches_token(entry.version)) return reject_target();
        // Return to X11 for consent before staging. On resubmission we run
        // the same checks against the original selection, never a new one.
        if (journaled && !job.sheet && !restoring) {
            if (current.info.st_size <= 0 || current.info.st_size > ExportUndoJournal::limit) {
                job.conflict = tr("Cannot back up empty files or files over 80 MiB");
                job.destination_changed = job.single;
                return EFBIG;
            }
            job.undo.previous.length = current.info.st_size;
            if (needs_review()) return 0;
            if (int error = job.undo.previous.measure(file.fd, job.cancelled)) return error;
            job.undo.phase = ExportUndoJournal::Preparing;
        }
    }
    if (cancelled()) return ECANCELED;
    ImagePixels canvas;
    if (job.sheet) {
        // Page batches already checkpointed the whole recipe before the first render.
        if (int error = journaled ? job.prepare_sheet(lock) : job.check_sources()) return error;
        if (!job.confirmed || job.recheck || job.space_blocked) return 0;
        if (!job.prepared) {
            if (int error = compose(job, canvas)) return error;
        }
        if (cancelled()) return ECANCELED;
    }
    auto &temporary = job.temporary;
    int out = -1;
    for (int attempt = 0; attempt < 16; ++attempt) {
        unsigned char random[12];
        if (getentropy(random, sizeof(random))) return errno;
        std::string leaf = ".szpontview-";
        for (auto byte : random) leaf += "0123456789abcdef"[byte & 15];
        temporary = folder + (folder == "/" ? "" : "/") + leaf;
        // Both paths must fit the tree operation's buffers, including cleanup.
        if (temporary.size() >= 256 || path.size() >= 256) return ENAMETOOLONG;
        out = openat(directory.fd, leaf.c_str(), O_CREAT | O_EXCL | O_NOFOLLOW | O_RDWR | O_CLOEXEC, 0600);
        if (out >= 0 || errno != EEXIST) break;
    }
    if (out < 0) return errno;
    auto &staged = job.staged;
    if (job.prepared) job.proof = job.prepared->proof;
    int error = job.copy_fd >= 0 ? job.proof.copy(job.copy_fd, out, job.cancelled, staged, bool(job.batch_step))
                : job.prepared ? job.prepared->stage(out, job.cancelled, staged)
                : job.sheet ? encode_png(out, canvas, {}, {0, 0, canvas.oriented_size()}, job.cancelled, staged, &job.proof)
                          : encode_png(out, job.pixels(), job.frame.transform, region, job.cancelled, staged, &job.proof,
                                       job.comparison ? &*job.comparison : nullptr, job.reference ? &job.reference->original : nullptr);
    // Enforce the viewer's input limit on actual compressed bytes, not the
    // conservative space estimate (large flat images can compress well).
    if (!error && job.comparison && job.proof.length > (32 << 20)) {
        job.conflict = tr("Comparison PNG exceeds the viewer's 32 MiB limit");
        error = EFBIG;
    }
    if (error) fversion(out, &staged);
    if (::close(out) && !error) error = errno;

    // Cleanup here is only for failures before the publication syscall.
    auto abandon = [&](int reason) {
        for (int attempt = 0; staged.filesystem && attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            if (!parent.capture(directory.fd) || !parent.same_object(selected_parent)) break;
            if (!szpont_publish_sibling(temporary.c_str(), nullptr, &staged, nullptr, &parent.version, epoch) ||
                errno != EAGAIN || epoch == szpont_tree_epoch()) break;
        }
        return reason;
    };
    if (error) return abandon(error);
    if (cancelled()) return abandon(ECANCELED);
    if (journaled) {
        if (fsync(directory.fd)) return abandon(errno);
        std::string bytes;
        job.recipe = false;
        if (!job.transfer(bytes, false)) return abandon(EINVAL);
        job.allocation = Export::Allocation::AccountLog;
        int failure = job.sheet || restoring ? job.record_stage(*lock, bytes) :
            job.undo.phase ? job.protect(lock, bytes) :
            job.journal.create(lock, bytes, job.checkpoint_unchanged, false);
        if (job.single && failure == ENOSPC && !lock && !job.undo.phase)
            job.conflict = tr("PNG log full; review unfinished exports in PNG log");
        if (failure && job.undo.phase == ExportUndoJournal::Preparing) {
            return abandon(failure);
        }
        if (failure && job.checkpoint_unchanged) return abandon(failure);
        if (failure) {
            job.outcome = Export::Unknown;
            return failure;
        }
    } else if (job.before_publish) {
        // Persist the stage name before recording its version. The journal
        // commit itself changes the tree epoch, so sample it only afterwards.
        if (fsync(directory.fd)) return abandon(errno);
        if (int failure = job.before_publish()) return job.checkpoint_unchanged ? abandon(failure) : failure;
    }
    auto stop = [&](int reason) {
        if (!journaled) return job.before_publish ? reason : abandon(reason);
        // Keep cancellation available through the last source check. Never
        // unlink a stage while a durable intent may still refer to it.
        if ((reason == ECANCELED || job.destination_changed) && !restoring &&
            !(job.undo.phase ? job.undo.discard(job.journal) : job.journal.retire())) {
            if (job.sheet) { job.rebuilding = false; job.recipe_size = 0; }
            return abandon(reason);
        }
        job.outcome = Export::Unknown;
        return reason;
    };
    auto epoch = szpont_tree_epoch();
    try {
        if (!parent.capture(directory.fd) || !parent.same_object(selected_parent)) {
            job.destination_changed = job.single;
            job.conflict = tr("PNG destination or folder changed");
            return stop(EAGAIN);
        }
        if ((journaled && !job.journal.current()) || (job.publication_guard && !job.publication_guard()) ||
            (job.undo.phase && !job.undo.current(job.journal.slot)) ||
            (job.document && !job.sheet && !job.document->detached() && !job.detached && !job.document->matches_path())) return stop(EAGAIN);
        if (job.sheet || job.comparison) {
            if (int failure = job.check_sources()) return stop(failure);
        }
        if ((job.single || job.sheet || job.comparison) && job.target.version && access(path.c_str(), W_OK)) {
            job.destination_changed = job.single;
            job.conflict = tr("Choose a separate writable PNG file");
            return stop(EACCES);
        }
        // A late collision is still a clean failure while we own the stage.
        // Never generate a different name behind the user's preview.
        if ((job.batch_step || job.sheet || job.comparison || job.single) && job.target_changed()) {
            job.destination_changed = true;
            return stop(EAGAIN);
        }
    } catch (const std::bad_alloc &) { return stop(ENOMEM); }
    const auto *target = job.target.version ? &*job.target.version : nullptr;
    pthread_mutex_lock(&mutex);
    if (cancelled() || stopping) {
        pthread_mutex_unlock(&mutex);
        return stop(ECANCELED);
    }
    int rc = szpont_publish_sibling(temporary.c_str(), path.c_str(), &staged, target, &parent.version, epoch);
    int cause = rc ? errno : 0;
    job.outcome = rc ? Export::Unknown : Export::Published;
    pthread_mutex_unlock(&mutex);
    // Independent batch copies have no checkpoint that could reuse a failed stage.
    if (rc && job.batch_step && !job.before_publish) return abandon(cause);
    if (!journaled) return job.reconcile(cause);
    if (rc) {
        if (!job.single) return cause;
        if (int error = job.resolve_publication_failure(cause)) return error;
    }
    if (int failure = job.reconcile()) return failure;
    return job.finish(*lock);
}

std::string ImageViewerWindow::filename_only(const std::string &path) const {
    size_t slash = path.find_last_of('/');
    return (slash != std::string::npos) ? path.substr(slash + 1) : path;
}

// Keep the stream and ordered index between slices. There is no final
// uninterruptible sort, and renders take priority at every batch boundary.
bool ImageViewerWindow::Worker::read_batch(Index &index) {
    if (index_generation.load() != index.generation) return true;
    if (!index.dir) {
        index.dir.reset(opendir(index.directory.c_str()));
        if (!index.dir) { index.failed = true; return true; }
    }
    for (int count = 0; count < 64; ++count) {
        if (index_generation.load() != index.generation) return true;
        errno = 0;
        auto *ent = readdir(index.dir.get());
        if (!ent) {
            if (errno == EINTR) continue;
            index.failed = errno != 0;
            if (!index.failed) {
                index.order.reserve(index.entries.size());
                for (const auto &path : index.entries) {
                    if (index_generation.load() != index.generation) break;
                    index.order.push_back(&path);
                }
            }
            return true;
        }
        std::string name = ent->d_name;
        size_t dot = name.find_last_of('.');
        if (dot == std::string::npos) continue;

        std::string ext = name.substr(dot);
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
        if (std::find(std::begin(image_extensions), std::end(image_extensions), ext) != std::end(image_extensions)) {
            std::string full = index.directory;
            if (full.back() != '/') full += '/';
            full += name;
            struct stat st{};
            if (stat(full.c_str(), &st) || !S_ISREG(st.st_mode)) continue;
            if (index.target.version.filesystem && st.st_dev == index.target.info.st_dev &&
                st.st_ino == index.target.info.st_ino && (index.renamed.empty() || full < index.renamed)) {
                Snapshot candidate;
                if (candidate.lookup(full) && candidate.same_object(index.target)) index.renamed = full;
            }
            index.entries.insert(std::move(full));
        }
    }
    return false;
}

void ImageViewerWindow::request_index() {
    if (!worker_ || worker_->stopping || directory_.empty() || (current_ && current_->collection)) return;
    if (loading_) { restart_index_ = true; return; }
    try {
        auto index = std::make_unique<Worker::Index>();
        index->directory = directory_;
        index->target = displayed_;
        pthread_mutex_lock(&worker_->mutex);
        index->generation = ++worker_->index_generation;
        worker_->pending_index.swap(index);
        index_pending_ = true;
        pthread_cond_signal(&worker_->wake);
        pthread_mutex_unlock(&worker_->mutex);
    } catch (const std::bad_alloc &) {
        drop_watch();
        fail(directory_, tr("Not enough memory to index folder"));
    }
}

Message ImageViewerWindow::current_label() const {
    if (current_ && (current_->clipboard_owner || (current_->collection &&
        current_->collection->at(current_->position).clipboard_image()))) return tr("Clipboard");
    if (current_ && current_->restored && !current_->recovered_source) return tr("Recovered image");
    return filename_only(current_file_);
}

bool ImageViewerWindow::fail(const Message &context, const Message &reason) {
    status_ = reason + ": " + context;
    update();
    return false;
}

// Only IFD0 describes the full image. Keep offsets relative to the TIFF
// header and bounded by this APP1 segment, never by the whole JPEG.
static int exif_orientation(const unsigned char *p, size_t size) {
    if (size < 14 || memcmp(p, "Exif\0\0", 6)) return 0;
    p += 6;
    size -= 6;
    const bool little = !memcmp(p, "II", 2);
    if (!little && memcmp(p, "MM", 2)) return 0;
    auto word = [little](const unsigned char *b) -> uint32_t {
        return little ? b[0] | (b[1] << 8) : (b[0] << 8) | b[1];
    };
    auto dword = [&](const unsigned char *b) {
        return little ? word(b) | (word(b + 2) << 16) : (word(b) << 16) | word(b + 2);
    };
    if (word(p + 2) != 42) return 0;
    const size_t offset = dword(p + 4);
    if (offset < 8 || offset > size - 2) return 0;
    const size_t count = word(p + offset);
    if (count > (size - offset - 2) / 12) return 0;
    for (size_t i = 0; i < count; ++i) {
        const auto *entry = p + offset + 2 + i * 12;
        // Orientation is one inline SHORT, not a pointer to another IFD.
        if (word(entry) != 0x0112 || word(entry + 2) != 3 || dword(entry + 4) != 1) continue;
        const int value = word(entry + 8);
        if (value >= 1 && value <= 8) return value;
    }
    return 0;
}

static int jpeg_orientation(const unsigned char *p, size_t size,
                            const std::atomic<uint64_t> &generation, uint64_t ticket) {
    if (size < 2 || p[0] != 0xff || p[1] != 0xd8) return 1;
    for (size_t pos = 2; pos < size && p[pos] == 0xff;) {
        if (generation.load() != ticket) break;
        do { ++pos; } while (pos < size && p[pos] == 0xff);
        if (pos == size) break;
        const unsigned marker = p[pos++];
        // Stop before entropy-coded data; standalone markers have no length.
        if (!marker || marker == 0xda || marker == 0xd9) break;
        if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd8)) continue;
        if (size - pos < 2) break;
        const size_t length = (p[pos] << 8) | p[pos + 1];
        if (length < 2 || length > size - pos) break;
        if (marker == 0xe1) {
            int value = exif_orientation(p + pos + 2, length - 2);
            if (value) return value;
        }
        pos += length;
    }
    return 1;
}

// stb skips PNG CRCs and tolerates missing BMP scanlines and truncated JPEGs.
static bool complete_payload(const unsigned char *p, size_t size, int w, int h) {
    if (size < 2) return false;
    if (p[0] == 0x89) {
        auto big_endian = [](const unsigned char *b) {
            return (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
        };
        for (size_t pos = 8; pos + 12 <= size;) {
            size_t length = big_endian(p + pos);
            if (length > size - pos - 12) return false;
            const auto *type = p + pos + 4;
            if (crc32(0, type, length + 4) != big_endian(type + length + 4)) return false;
            if (!memcmp(type, "IEND", 4)) return length == 0;
            pos += length + 12;
        }
        return false;
    }
    if (p[0] == 0xff && p[1] == 0xd8) {
        for (size_t i = size - 1; i > 0; --i)
            if (p[i] == 0xd9 && p[i - 1] == 0xff) return true;
        return false;
    }
    if (p[0] != 'B' || p[1] != 'M') return true;
    if (size < 26) return false;
    uint32_t offset, header;
    memcpy(&offset, p + 10, 4);
    memcpy(&header, p + 14, 4);
    size_t depth = header == 12 ? 24 : 28;
    if (size < depth + 2 || offset > size || offset < 14ull + header) return false;
    size_t bits = p[depth] + 256u * p[depth + 1];
    return bits && ((w * bits + 31) / 32) * 4 * h <= size - offset;
}

// Keep input order, including across directories. Probe signatures only;
// full validation and pixel allocation happen on demand.
std::shared_ptr<const ImageViewerWindow::Files> ImageViewerWindow::Worker::Index::selection(
    const Files &input, const std::atomic<uint64_t> &generation, uint64_t ticket) {
    auto images = std::make_shared<Files>();
    std::set<std::string> paths;
    std::set<std::tuple<uint64_t, uint64_t, uint64_t>> objects;
    for (const auto &entry : input) {
        const auto &input_path = entry.path;
        if (generation.load() != ticket) return {};
        if (input_path.empty() || input_path.find('\0') != std::string::npos) continue;
        auto path = input_path;
        if (path.compare(0, 2, "./") == 0 && path[2] != '/') path.erase(0, 2);
        if (!absolute(path)) continue;
        if (!paths.insert(path).second) continue;
        struct stat st{};
        if (stat(path.c_str(), &st) || !S_ISREG(st.st_mode)) continue;
        File file(path);
        Snapshot snap;
        if (!snap.capture(file.fd) || !S_ISREG(snap.info.st_mode)) continue;
        if (snap.info.st_size < 8 || snap.info.st_size > (32 << 20)) continue;
        unsigned char header[8];
        ssize_t n;
        do { n = read(file.fd, header, sizeof(header)); } while (n < 0 && errno == EINTR);
        Snapshot after;
        if (!after.capture(file.fd) || !snap.matches(after)) continue;
        if (n != sizeof(header) || (memcmp(header, "\x89PNG\r\n\x1a\n", 8) &&
            memcmp(header, "\xff\xd8\xff", 3) && memcmp(header, "BM", 2))) continue;
        const auto &v = snap.version;
        if (v.filesystem && !objects.emplace(v.filesystem, v.inode, v.generation).second) continue;
        if (!v.filesystem && snap.info.st_ino &&
            !objects.emplace(snap.info.st_dev, snap.info.st_ino, 0).second) continue;
        Snapshot parent;
        if (!parent.lookup(parent_path(path), true)) continue;
        images->push_back({{std::move(path), snap.token(), parent.token()}, snap});
    }
    return images;
}

bool ImageViewerWindow::Worker::decode_collection(Job &job) {
    auto &doc = *job.document;
    // Only CLI/drop paths need discovery. Picker records are already ordered
    // and approved; even distinct names for one inode have separate slots.
    if (doc.mode == OpenMode::Paths) {
        auto images = Index::selection(*doc.collection, generation, job.generation);
        if (!images) return false;
        doc.collection = std::move(images);
        doc.position = 0;
        doc.remaining = doc.collection->size();
    } else if (doc.mode == OpenMode::Selection) {
        auto files = std::make_shared<Files>(*doc.collection);
        for (auto &entry : *files) {
            if (obsolete(job)) return false;
            Snapshot named;
            if (named.lookup(entry.path) && named.matches_choice(entry)) entry.pinned = named;
        }
        doc.collection = std::move(files);
    }
    // A bounded pass skips unreadable entries without removing their slots:
    // an atomic replacement can make a previously corrupt image usable again.
    const auto &images = *doc.collection;
    while (doc.remaining) {
        if (obsolete(job)) return false;
        doc.path = images[doc.position].path;
        job.error.clear();
        bool decoded = decode(job);
        if (job.conflict) return false;
        if (decoded) return true;
        doc.require_version = false; // the offered revision belonged only to the skipped slot
        ++doc.skipped;
        --doc.remaining;
        doc.position = (doc.position + (doc.mode == OpenMode::Previous ? images.size() - 1 : 1)) % images.size();
    }
    if (!job.error) job.error = tr("No readable PNG, JPEG or BMP in selection");
    return false;
}

bool ImageViewerWindow::Worker::decode(Job &job) {
    auto &doc = *job.document;
    const auto &path = doc.path;
    auto fail = [&](Message error) { job.error = error; return false; };
    if (doc.clipboard_owner) {
        if (doc.png.empty() || doc.png.size() > X11Backend::clipboard_limit) return fail(tr("Invalid PNG size"));
        return decode_pixels(job, doc.png);
    }
    auto changed = [&] {
        job.conflict = true;
        if (job.report) return fail(doc.position ? tr("PNG changed during reading") : tr("Original changed during reading"));
        return fail(tr("Selected image changed"));
    };
    // A replaced selection must stop the collection pass, not silently skip
    // to the next readable image. resolve_conflict checks identity before reload.
    const bool approved = doc.collection && has_choice((*doc.collection)[doc.position]);
    auto base = doc.collection ? (*doc.collection)[doc.position].base : job.probe_base;
    struct stat st{};
    if (!base && stat(path.c_str(), &st)) return approved && doc.require_version ? changed() : fail(tr("Cannot read image"));
    if (base && !base->current()) return fail(tr(PortableCollection::changed));
    if (!base && !S_ISREG(st.st_mode)) return approved ? changed() : fail(S_ISDIR(st.st_mode) ? tr("Directory, not an image") : tr("Not a regular file"));
    const bool report_png = job.report && doc.position == 1;
    File file(path, report_png ? O_NOFOLLOW : 0, base.get());
    if (file.fd < 0 && (errno == EACCES || errno == EPERM)) return fail(viewer_error(errno));
    if (base && file.fd < 0) return fail(base->current() ? tr("Missing, inaccessible or linked image") : tr(PortableCollection::changed));
    Snapshot before, after, named;
    Snapshot parent;
    if (!job.thumbnail || job.probe) {
        doc.source_parent = {};
        if (parent.lookup(parent_path(path), true)) doc.source_parent = parent.token();
    }
    if (!before.capture(file.fd)) return fail(tr("Cannot read image"));
    if (doc.collection && !(*doc.collection)[doc.position].accepts(before)) return changed();
    if (doc.require_version && !before.matches(doc.expected)) return changed();
    if (!base && (st.st_dev != before.info.st_dev || st.st_ino != before.info.st_ino))
        return approved ? changed() : fail(tr("File changed before reading"));
    if (!S_ISREG(before.info.st_mode)) return fail(tr("Not a regular file"));
    if (job.thumbnail) {
        if (job.validate && before.matches(doc.expected)) {
            job.unchanged = true;
            return true;
        }
        job.validate = false;
        doc.expected = before;
    }
    if (before.info.st_size <= 0) return fail(tr("Empty image"));
    if (before.info.st_size > (32 << 20)) return fail(tr("File exceeds 32 MiB"));
    const int size = static_cast<int>(before.info.st_size);
    if (job.comparing || job.budget) {
        if (job.budget <= size_t(size)) return fail(tr("Image exceeds memory limit"));
        decoder_budget = std::min(decoder_limit, job.budget - size);
    }
    std::string bytes(size, '\0');
    uLong checksum = 0;
    for (int pos = 0; pos < size;) {
        if (obsolete(job)) return false;
        ssize_t n = read(file.fd, bytes.data() + pos, std::min(size - pos, 65536));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return fail(tr("Cannot read image"));
        if (!n) return after.capture(file.fd) && !before.matches(after) ? changed() : fail(tr("Unexpected end of file"));
        if (report_png) checksum = crc32(checksum, reinterpret_cast<const Bytef *>(bytes.data() + pos), n);
        pos += static_cast<int>(n);
    }
    auto stable = [&] {
        return after.capture(file.fd) && before.matches(after) && named.lookup(path) && before.matches(named) &&
               (!job.probe_base || job.probe_base->matches(path, before.version)) &&
               (!doc.collection || (*doc.collection)[doc.position].accepts(named));
    };
    if (!stable()) return changed();
    // Check the exact buffer passed to stb, not a previous open of the path.
    if (report_png && (size != job.report->proof.length || checksum != job.report->proof.checksum ||
                       size < 8 || memcmp(bytes.data(), "\x89PNG\r\n\x1a\n", 8)))
        return fail(tr("PNG does not match export proof"));
    bool decoded = decode_pixels(job, bytes);
    if (!stable()) {
        doc.original = {};
        return changed();
    }
    if (!decoded) return false;
    if (job.report) {
        auto expected = report_png ? job.report->output : job.report->source;
        if (expected.valid() && !(doc.original.oriented_size() == expected))
            return fail(report_png ? tr("PNG dimensions changed") : tr("Original dimensions changed"));
    }
    doc.expected = before;
    return true;
}

bool ImageViewerWindow::Worker::decode_pixels(Job &job, std::string &encoded) {
    const auto *bytes = reinterpret_cast<const unsigned char *>(encoded.data());
    const int size = static_cast<int>(encoded.size());
    auto fail = [&](Message error) { job.error = error; return false; };
    int w, h, channels;
    if (!stbi_info_from_memory(bytes, size, &w, &h, &channels))
        return fail(tr("Invalid or unsupported image (PNG, JPEG, BMP)"));
    if (bytes[0] == 'B' && h < 0 && h >= -STBI_MAX_DIMENSIONS) h = -h;
    if (w <= 0 || h <= 0 || w > STBI_MAX_DIMENSIONS || h > STBI_MAX_DIMENSIONS ||
        static_cast<size_t>(w) * h > (16u << 20)) return fail(tr("Image exceeds dimension or memory limit"));
    if ((job.comparing || job.budget) && size_t(w) * h * 8 > job.budget) return fail(tr("Image exceeds memory limit"));
    const int orientation = jpeg_orientation(bytes, size, generation, job.generation);
    if (obsolete(job)) return false;
    if (job.measure) {
        *job.measure = orientation >= 5 ? PngSize{h, w} : PngSize{w, h};
        return true;
    }
    if (!complete_payload(bytes, size, w, h)) return fail(tr("Incomplete or corrupt image"));
    int decoded_w, decoded_h;
    std::unique_ptr<unsigned char, decltype(&stbi_image_free)> data(
        stbi_load_from_memory(bytes, size, &decoded_w, &decoded_h, &channels, 4), stbi_image_free);
    if (!data || decoded_w != w || decoded_h != h) return fail(tr("Corrupt image or decoder memory limit"));
    if (job.probe && !job.thumbnail) return true;
    std::string().swap(encoded);
    if (obsolete(job)) return false;
    // Normalize once during the decoder-to-document copy. View geometry and
    // PNG export then only need to account for the user's manual transform.
    const Orientation exif{
        orientation >= 5,
        orientation == 2 || orientation == 3 || orientation == 6 || orientation == 7,
        orientation == 3 || orientation == 4 || orientation == 7 || orientation == 8
    };
    const auto [sw, sh] = PngSize{w, h}.oriented(exif);
    if (job.thumbnail) {
        // Sample directly from stb's buffer, without a second full-size RGBA copy.
        const float scale = std::min({1.f, float(job.canvas.width) / sw, float(job.canvas.height) / sh});
        const int tw = std::max(1, int(sw * scale)), th = std::max(1, int(sh * scale));
        job.surface.resize(tw, th);
        if (!job.surface.pixman_image()) return fail(tr("Cannot allocate thumbnail"));
        for (int y = 0; y < th; ++y) {
            if (obsolete(job)) return false;
            const int v = (2 * y + 1) * sh / (2 * th);
            for (int x = 0; x < tw; ++x) {
                const int u = (2 * x + 1) * sw / (2 * tw);
                const auto *p = data.get() + 4 * exif.index(u, v, w, h);
                int a = p[3];
                job.surface.scanline(y)[x] = Color(p[0] * a / 255, p[1] * a / 255, p[2] * a / 255, a).to_argb();
            }
        }
        return true;
    }
    ImagePixels original{sw, sh, std::unique_ptr<unsigned char[]>(new unsigned char[w * h * 4])};
    for (int y = 0; y < original.height; ++y) {
        if (obsolete(job)) return false;
        auto *row = original.rgba.get() + y * original.width * 4;
        if (!exif.transpose && !exif.flip_x) {
            memcpy(row, data.get() + exif.index(0, y, w, h) * 4, w * 4);
            continue;
        }
        for (int x = 0; x < original.width; ++x) {
            memcpy(row + x * 4, data.get() + exif.index(x, y, w, h) * 4, 4);
        }
    }
    job.document->original = std::move(original);
    return true;
}

static size_t surface_bytes(const BitmapSurface &surface) {
    return size_t(surface.width()) * surface.height() * 4;
}

static size_t pixel_bytes(const ImagePixels &pixels) {
    return size_t(pixels.width) * pixels.height * 4;
}

void ImageViewerWindow::submit_copy(const std::shared_ptr<Export> &job) {
    if (!worker_available() || exporting_ || loading_ || pasting_ || transforming() || cropping_ ||
        job->generation != worker_->generation || job->edit_generation != edit_generation_ ||
        job->document != current_ || bool(job->comparison) != bool(comparison_) ||
        (comparison_ && comparison_->reference != job->reference))
        return (void)fail(tr("Clipboard"), tr("View changed; start a new copy"));

    // Keep the editor, comparison previews, one page and the X11 snapshot
    // within the comparison renderer's 256 MiB working set. Decode one cell at a time.
    constexpr size_t limit = 256u << 20;
    size_t used = pixel_bytes(current_->original) + surface_bytes(rendered_surface_) +
                  2 * X11Backend::clipboard_limit + (1u << 20);
    if (job->resized) used += pixel_bytes(*job->resized);
    if (comparison_) {
        auto &preview = *comparison_->ready;
        used += surface_bytes(preview.surface) + surface_bytes(preview.peer->surface);
        if (job->reference != current_) used += pixel_bytes(job->reference->original);
        if (!job->comparison->dimensions(job->frame.region().size, job->reference->original.oriented_size()).valid())
            return (void)fail(tr("Clipboard"), tr("Comparison exceeds 16384 px per side or 16 MP"));
    }
    if (job->sheet) {
        auto size = job->layout.dimensions(job->sheet->size());
        if (!size.valid()) return (void)fail(tr("Clipboard"), tr("Invalid sheet dimensions"));
        used += size_t(size.width) * size.height * 4;
    }
    if (used >= limit) return (void)fail(tr("Clipboard"), tr("Copy exceeds 256 MiB memory limit"));
    if (job->sheet) job->cell_budget = limit - used;
    job->error = 0;
    job->conflict.clear();
    submit_export(job);
}

bool ImageViewerWindow::finish_copy(const std::shared_ptr<Export> &job) {
    if (job->cancelled || job->error == ECANCELED) {
        notice_ = tr("Copy cancelled");
        return false;
    }
    auto failed = [&](Message reason) {
        std::string().swap(job->png);
        fail(tr("Clipboard"), reason);
        confirm_->present(job->sheet ? tr("Cannot copy sheet page") : job->comparison ? tr("Cannot copy comparison") :
                          tr("Cannot copy PNG"), status_, tr("Retry"), [this, job] { submit_copy(job); });
        return false;
    };
    if (job->conflict) return failed(job->conflict);
    if (job->error == EFBIG) return failed(tr("PNG exceeds 8 MiB"));
    if (job->error) return failed(viewer_error(job->error));
    try {
        if (job->edit_generation != edit_generation_ || (!job->sheet && !job->detached && !current_->detached() &&
            !current_->matches_path())) return failed(tr("Source changed while copying"));
        if (job->check_sources()) return failed(job->conflict);
        std::map<std::string, std::string> formats;
        formats.emplace(X11Backend::png_format, std::move(job->png));
        if (!X11Backend::instance().copy_data(backend_handle(), formats)) return failed(tr("Cannot copy image"));
    } catch (const std::bad_alloc &) { return failed(tr("Not enough memory to copy image")); }
    notice_ = job->sheet ? tr("Copied sheet page to clipboard") : job->comparison ? tr("Copied comparison to clipboard") :
              tr("Copied PNG to clipboard");
    return true;
}

void ImageViewerWindow::Worker::inspect_import(Job &job, Import &list) {
    // Resize requests may replace a render revision. Keep completed probes
    // on the document; only the worker touches these until publication.
    auto &records = list.input.records;
    auto *clip = list.clipboard.get();
    if (clip && records.empty()) {
        job.error = list.prepare_clipboard();
        if (job.error) return;
    }
    const auto &base = list.input.base;
    if (base && !base->current()) { job.error = tr(PortableCollection::changed); return; }
    if (list.read && !list.source_current()) { job.error = tr("List changed or unavailable; select it again"); return; }
    if (list.committing) {
        for (const auto &entry : list.approved) {
            if (stale(job)) return;
            Snapshot named;
            if (entry.audit(named) != Entry::Valid) { job.error = tr("Source changed; review files again"); return; }
        }
        Session check;
        std::string bytes;
        if (!check.encode(bytes, &list.approved)) job.error = tr("Cannot save combined collection within limits");
        else if (!list.source_current()) job.error = tr("List changed or unavailable; select it again");
        return;
    }
    if (!list.input.sources.empty() && !list.read) {
        job.error = list.read_sources();
        if (job.error) return;
    }
    if (!clip && !list.expanded) {
        if (!list.scan.expand(list.input, [&] { return obsolete(job); }, [](const std::string &name) {
            auto dot = name.rfind('.');
            if (dot == name.npos) return false;
            for (auto ext : image_extensions) if (!strcasecmp(name.c_str() + dot, ext)) return true;
            return false;
        })) return;
        list.expanded = true;
    }
    list.approved.reserve(records.size());
    for (; list.cursor < records.size(); ++list.cursor) {
        if (stale(job)) return;
        if (base && !base->current()) { job.error = tr(PortableCollection::changed); return; }
        auto &record = records[list.cursor];
        if (clip && record.error.empty()) {
            if (clip->paths.count(record.path)) record.error = tr("Duplicate path");
            else if (list.original->size() + list.approved.size() >= CollectionInput::max_records)
                record.error = tr("Collection full");
        }
        if (record.retry) list.retryable.insert(list.cursor);
        if (!clip && record.error.empty() && !list.previous.empty()) {
            auto old = list.previous.find({record.source, record.path});
            if (old != list.previous.end()) {
                Snapshot named;
                if (old->second.entry.audit(named) == Entry::Valid) {
                    list.verified.emplace(list.cursor, old->second.entry);
                    list.previews.emplace(list.cursor, std::move(old->second.preview));
                    continue;
                }
                record.error = tr("Previously verified image changed or unavailable");
            }
        }
        if (record.error.empty()) {
            Job probe;
            probe.generation = job.generation;
            probe.probe = true;
            probe.thumbnail = !clip;
            probe.canvas = {0, 0, 40, 32};
            const auto &sources = list.input.sources;
            const bool direct = !sources.empty() && !sources[record.origin].manifest;
            probe.probe_base = direct ? nullptr : base;
            probe.document = std::make_shared<Document>();
            auto &doc = *probe.document;
            doc.path = record.path;
            if (direct) doc.collection = std::make_shared<Files>(Files{{sources[record.origin].file, {}}});
            if (probe.probe_base && !probe.probe_base->resolve(record.path, doc.path)) record.error = tr("Expected a relative path without parent steps");
            else if (!absolute(doc.path)) record.error = tr("Cannot resolve path within 4095 bytes");
            else if (!decode(probe)) {
                if (obsolete(job)) return;
                record.error = probe.error ? probe.error : tr("Cannot verify image");
                list.retryable.insert(list.cursor);
            } else {
                FilePicker::OpenFile file{doc.path, doc.expected.token(), doc.source_parent};
                const size_t cost = Import::per_file + doc.path.size();
                if (record.folder && (Audit::key(record.parent) != Audit::key(file.parent) ||
                    Audit::key(record.image) != Audit::key(file.version) || record.image.changes != file.version.changes)) {
                    record.error = tr("Selected image changed");
                    list.retryable.insert(list.cursor);
                } else if (clip && !clip->versions.empty() &&
                    (!doc.expected.matches_token(clip->versions[list.cursor]) ||
                     doc.expected.version.changes != clip->versions[list.cursor].changes)) {
                    record.error = tr("Changed since copied");
                } else if (clip && clip->identities.count(Audit::key(file.version))) {
                    record.error = tr("Duplicate image");
                } else if (!file.parent.inode || !file.version.inode || !doc.expected.matches_choice(file)) {
                    record.error = tr("Cannot verify image or parent folder");
                    list.retryable.insert(list.cursor);
                } else if (!probe.thumbnail && cost > list.remaining) record.error = tr("Saved collection exceeds 512 KiB");
                else {
                    if (clip) {
                        clip->paths.insert(file.path);
                        clip->identities.insert(Audit::key(file.version));
                    }
                    Entry entry{std::move(file), doc.expected, probe.probe_base};
                    if (!clip) list.verified.emplace(list.cursor, entry);
                    if (probe.thumbnail) list.previews.emplace(list.cursor, std::move(probe.surface));
                    else {
                        list.approved.push_back(std::move(entry));
                        list.remaining -= cost;
                    }
                    continue;
                }
            }
        }
        list.issues.push_back(list.cursor);
        if (clip) continue;
        const auto label = record.display_path();
        const bool pl = polish();
        std::fprintf(stderr, tr("SzpontView: --files0-from: record %zu: %s%s%s\n").render(pl).c_str(),
                     record.source + 1, record.error.render(pl).c_str(), label.empty() ? "" : ": ", label.c_str());
    }
}

void ImageViewerWindow::Worker::render(Job &job) {
    if (job.document->importing) return inspect_import(job, *job.document->importing);
    if (job.peer) {
        auto &peer = *job.peer;
        if (job.report && (job.error = job.report->status())) return;
        render(peer);
        if (stale(job)) return;
        if (peer.error) { job.error = peer.error; return; }
        job.budget = peer.budget - surface_bytes(peer.surface);
    }
    if (job.thumbnail) { decode(job); return; }
    if (job.restoring) {
        auto &doc = *job.document;
        if (!doc.restored && !doc.recovery->read(doc, true)) {
            job.error = tr("Incomplete or corrupt recovery snapshot");
            return;
        }
        job.view = *doc.restored;
        job.view.local = true;
    }
    if (job.document->inspection) {
        job.document->inspection->inspect(generation);
        return;
    }
    if (!job.document->original.rgba &&
        !((job.document->mode == OpenMode::Exact || job.document->mode == OpenMode::Compare ||
           job.document->mode == OpenMode::Slide || job.document->mode == OpenMode::Merge ||
           job.document->mode == OpenMode::Reapprove || job.document->mode == OpenMode::Rebase)
          ? decode(job) : decode_collection(job))) return;
    if (stale(job)) return;
    const auto &original = job.raw_reference ? job.peer->document->original : job.document->original;
    if (job.external_reference) {
        if (pixel_bytes(original) > job.budget) { job.error = tr("Comparison exceeds memory limit"); return; }
        job.budget -= pixel_bytes(original);
    }
    const auto base = Frame::original(original.oriented_size());
    if (job.raw_reference) {
        job.view.history = {};
        job.view.history.states[0] = base;
        job.resized.reset();
    }
    if (job.opening && !job.restoring) {
        job.view.history.states[0] = base;
        auto &doc = *job.document;
        if (job.rebase) {
            if (!job.rebase->rebase(original.oriented_size(), job.view.history)) {
                job.error = tr("Cannot transfer crop or resize within image limits");
                return;
            }
        } else if (!job.comparing && doc.collection) {
            const auto &edit = (*doc.collection)[doc.position].edit;
            if (edit && !edit->restore(original.oriented_size(), job.view.history)) {
                if (doc.mode == OpenMode::Rebase) { job.error = tr("Preview dimensions changed"); return; }
                job.invalid_edit = true;
            }
        }
    }
    if (job.pixels_only) return;
    const auto frame = job.view.frame();
    if (!frame.valid(original.oriented_size())) {
        job.error = tr("Invalid image geometry");
        return;
    }
    const auto &scale = frame.resize;
    if (job.rebase && !(scale == base.resize)) {
        size_t bytes = 4ull * scale.size.width * scale.size.height;
        if (bytes > job.budget) { job.error = tr("Comparison exceeds memory limit"); return; }
        job.budget -= bytes;
    }
    if (!job.resized && !(scale == base.resize)) {
        auto pixels = std::make_shared<ImagePixels>();
        int error = resample(original, scale.size, scale.nearest, *pixels, revision, job.revision, scale.source);
        if (error) {
            job.error = error == ENOMEM ? tr("Not enough memory to resize image") : tr("Cannot resize image");
            return;
        }
        job.resized = std::move(pixels);
    }
    const auto &source = job.resized ? *job.resized : original;
    auto canvas = job.canvas;
    auto &zoom = job.view.zoom;
    const auto transform = job.view.transform();
    const bool fit = job.view.fit;
    const auto region = frame.region();
    if (!region.fits(source.oriented_size(transform))) {
        job.error = tr("Crop outside image bounds");
        return;
    }
    const auto extent = job.composite ? job.composite->dimensions(region.size, job.peer->document->original.oriented_size()) : region.size;
    const auto [eff_orig_w, eff_orig_h] = extent;

    int avail_w = canvas.width - job.margin;
    int avail_h = canvas.height - job.margin;
    if (avail_w < 10) avail_w = 10;
    if (avail_h < 10) avail_h = 10;

    int target_w = 0;
    int target_h = 0;

    if (job.comparing) {
        const double fit_scale = fit ? std::min({1.0, double(avail_w) / eff_orig_w, double(avail_h) / eff_orig_h}) : 1.0;
        target_w = std::max(1, int(eff_orig_w * fit_scale * zoom));
        target_h = std::max(1, int(eff_orig_h * fit_scale * zoom));
        job.view.pan_x *= target_w;
        job.view.pan_y *= target_h;
    } else if (fit) {
        float scale_w = (float)avail_w / (float)eff_orig_w;
        float scale_h = (float)avail_h / (float)eff_orig_h;
        float fit_scale = std::min(scale_w, scale_h);
        if (fit_scale > 1.0f) fit_scale = 1.0f; // don't upscale beyond 100% on fit
        // Keep the same image point under the viewport centre when the
        // swapped aspect ratio changes the fit scale.
        job.view.pan_x *= double(fit_scale) / zoom;
        job.view.pan_y *= double(fit_scale) / zoom;
        job.view.pan_x = std::clamp(job.view.pan_x, -1000000.0, 1000000.0);
        job.view.pan_y = std::clamp(job.view.pan_y, -1000000.0, 1000000.0);
        zoom = fit_scale;
        target_w = (int)(eff_orig_w * fit_scale);
        target_h = (int)(eff_orig_h * fit_scale);
    } else {
        target_w = (int)(eff_orig_w * zoom);
        target_h = (int)(eff_orig_h * zoom);
    }

    target_w = std::max(1, target_w);
    target_h = std::max(1, target_h);
    // Clip in destination coordinates before allocating. Keep the full target
    // dimensions for inverse mapping so panning never changes the zoom.
    int cw = std::max(1, canvas.width), ch = std::max(1, canvas.height);
    auto rounded = [](double v) { return int(v + (v < 0 ? -0.5 : 0.5)); };
    int x = (cw - target_w) / 2 + rounded(job.view.pan_x);
    int y = (ch - target_h) / 2 + rounded(job.view.pan_y);
    job.bounds = {x, y, target_w, target_h};
    job.offset = {std::max(0, x), std::max(0, y)};
    int width = std::min(cw, x + target_w) - job.offset.x;
    int height = std::min(ch, y + target_h) - job.offset.y;
    if (width <= 0 || height <= 0) return;
    if (int64_t(width) * height > 10000000 || (job.comparing && size_t(width) * height * 4 > job.budget)) {
        job.error = tr("Preview exceeds memory limit");
        return;
    }
    job.surface.resize(width, height);
    if (!job.surface.pixman_image()) {
        job.error = tr("Cannot allocate preview");
        return;
    }
    for (int dy = 0; dy < height; ++dy) {
        if (stale(job)) return;
        int sy = int64_t(dy + job.offset.y - y) * eff_orig_h / target_h;
        for (int dx = 0; dx < width; ++dx) {
            int sx = int64_t(dx + job.offset.x - x) * eff_orig_w / target_w;
            unsigned char sample[4];
            const unsigned char *p = sample;
            if (job.composite) job.composite->pixel(sample, sx, sy, extent, source, transform, region, job.peer->document->original);
            else p = source.pixel(region.x + sx, region.y + sy, transform);
            int a = p[3];
            job.surface.scanline(dy)[dx] = Color(p[0] * a / 255, p[1] * a / 255, p[2] * a / 255, a).to_argb();
        }
    }
}

bool ImageViewerWindow::open_files0(CollectionInput input) try {
    auto list = std::make_shared<Import>();
    list->input = std::move(input);
    const auto &sources = list->input.sources;
    if (sources.empty()) return check_import(std::move(list));
    auto first = std::find_if(sources.begin(), sources.end(), [](const auto &s) { return s.manifest; });
    if (first == sources.end() || !worker_available()) return false;
    choose_list_mode(parent_path(first->file.path), [this, list](Base base) {
        list->input.base = std::move(base);
        if (!current_ || (current_->collection && !draft_.deferred && !profile_busy_ && !pending_sync_ && !pending_profile_))
            return (void)check_import(list);
        // Keep the current canvas, selection and unsaved edit history intact.
        auto &windows = result_windows_;
        windows.erase(std::remove_if(windows.begin(), windows.end(), [](const auto &w) { return !w->is_visible(); }), windows.end());
        auto viewer = std::make_shared<ImageViewerWindow>();
        windows.push_back(viewer);
        viewer->show();
        viewer->check_import(list);
    });
    return true;
} catch (const std::bad_alloc &) {
    return fail(tr("collection"), tr("Not enough memory to check image list"));
}

bool ImageViewerWindow::check_import(std::shared_ptr<Import> list) try {
    if (!worker_available()) return fail(tr("collection"), tr("Image worker unavailable"));
    if (closing_ || loading_) return false;
    if (!list->clipboard && current_) {
        if (!current_->collection || draft_.deferred || profile_busy_ || pending_sync_ || pending_profile_)
            return fail(tr("collection"), tr("Collection busy; finish the current operation first"));
        list->original = current_->collection;
        list->profile = profile_generation_;
    }
    auto doc = std::make_shared<Document>();
    doc->path = list->clipboard ? "Clipboard" : list->input.sources.empty() ? "--files0-from" : list->input.sources.front().file.path;
    doc->importing = std::move(list);
    ++worker_->generation;
    loading_ = std::move(doc);
    update();
    return request_render();
} catch (const std::bad_alloc &) {
    return fail(tr("collection"), tr("Not enough memory to check image list"));
}

struct ImageViewerWindow::ProjectReview final : ViewerWindow {
    ImageViewerWindow &viewer;
    std::shared_ptr<Import> list;
    std::shared_ptr<ViewList> rows = std::make_shared<ViewList>();
    std::shared_ptr<ViewLabel> summary = std::make_shared<ViewLabel>("");
    std::shared_ptr<ViewButton> toggle = std::make_shared<ViewButton>(tr("Include"));
    std::shared_ptr<ViewButton> open = std::make_shared<ViewButton>(tr("Open"));
    std::shared_ptr<ViewButton> append = std::make_shared<ViewButton>(tr("Append images"));
    std::vector<size_t> order;
    std::set<size_t> repeats;

    void focus(int i) {
        toggle->set_enabled(i >= 0 && size_t(i) < order.size() && list->verified.count(order[i]));
        toggle->set_text(i >= 0 && size_t(i) < order.size() && list->selected.count(order[i]) ? tr("Skip") : tr("Include"));
        update();
    }

    void refresh(int index) {
        std::vector<ViewEntry> items;
        size_t bytes = Import::header;
        for (auto i : order) {
            const auto &row = list->input.records[i];
            bool chosen = list->selected.count(i);
            if (chosen) bytes += Import::per_file + list->verified.at(i).path.size();
            Message label = row.error.empty() ? (chosen ? "[+] " : "[ ] ") : "[!] " + row.error + " · ";
            if (repeats.count(i)) label += tr("Duplicate image") + " · ";
            label += viewer.filename_only(row.display_path());
            auto detail = "#" + std::to_string(row.source + 1) + " · " + (row.folder ? tr("Folder") : tr("Direct")) + " · " + row.display_path();
            if (!list->input.sources.empty()) {
                const auto &source = list->input.sources[row.origin];
                if (source.manifest) {
                    auto prefix = viewer.filename_only(source.file.path) + " · ";
                    if (list->input.base) prefix += list->input.base->root() + " · ";
                    detail = prefix + detail;
                }
            }
            items.push_back({std::move(label), std::move(detail), {}});
        }
        rows->set_entries(std::move(items), true);
        rows->set_selected(index);
        focus(index);
        auto count = list->selected.size();
        bool fits = count <= CollectionInput::max_records && bytes <= CollectionInput::max_bytes;
        summary->set_text(fits ? tr("Selected: ") + std::to_string(count) + " / " + std::to_string(list->verified.size()) +
            "   ·   " + std::to_string(list->issues.size()) + " [!]" : tr("Selection too large; select fewer files."));
        open->set_enabled(count && fits);
        append->set_enabled(count && fits && list->original && count + list->original->size() <= CollectionInput::max_records);
    }

    bool current() {
        if (viewer.session_current(list->ticket) && viewer.worker_revision() == list->revision &&
            (!list->original || (viewer.current_ && viewer.current_->collection == list->original &&
                                 list->profile == viewer.profile_generation_))) return true;
        return viewer.fail(tr("collection"), tr("View changed; choose the list again"));
    }

    void accept(bool add) {
        if (!current() || list->selected.empty()) return;
        list->approved.clear();
        for (auto i : order) if (list->selected.count(i)) list->approved.push_back(list->verified.at(i));
        close();
        if (add) return viewer.append_files(list);
        list->committing = true;
        if (!viewer.current_) { viewer.check_import(list); return; }
        auto &windows = viewer.result_windows_;
        windows.erase(std::remove_if(windows.begin(), windows.end(), [](const auto &w) { return !w->is_visible(); }), windows.end());
        auto window = std::make_shared<ImageViewerWindow>();
        windows.push_back(window);
        window->show();
        window->check_import(list);
    }

    void retry() {
        if (!current()) return;
        auto next = std::make_shared<Import>();
        next->input.sources = list->input.sources;
        next->read = list->read;
        next->input.base = list->input.base;
        next->scan.sources = std::move(list->scan.sources);
        std::set<size_t> failed;
        for (auto i : list->retryable) failed.insert(list->input.records[i].source);
        size_t rank = 0;
        for (auto i : order) {
            auto entry = list->verified.find(i);
            if (entry == list->verified.end()) continue;
            auto &row = list->input.records[i];
            next->previous.emplace(Import::Origin{row.source, row.path}, Import::Previous{
                std::move(entry->second), std::move(list->previews.at(i)), bool(list->selected.count(i)), rank++});
        }
        for (auto &row : list->input.records)
            if (!failed.count(row.source)) next->scan.retained[row.source].push_back(std::move(row));
        close();
        viewer.check_import(next);
    }

    ProjectReview(ImageViewerWindow &owner, std::shared_ptr<Import> input)
        : ViewerWindow(724, 474, tr("Import NUL path list")), viewer(owner), list(std::move(input)) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int w, int h = 32) {
            place_control(widget, x, y, w, h);
        };
        std::set<Audit::Identity> seen;
        std::vector<size_t> ranks(list->input.records.size(), size_t(-1));
        if (list->original) for (const auto &entry : *list->original) seen.insert(Audit::key(entry.version));
        for (size_t i = 0; i < list->input.records.size(); ++i) {
            order.push_back(i);
            auto entry = list->verified.find(i);
            if (entry == list->verified.end()) continue;
            if (!seen.insert(Audit::key(entry->second.version)).second) repeats.insert(i);
            const auto &row = list->input.records[i];
            auto old = list->previous.find({row.source, row.path});
            if (old != list->previous.end()) ranks[i] = old->second.rank;
            if (old == list->previous.end() ? !repeats.count(i) : old->second.selected) list->selected.insert(i);
        }
        if (!list->previous.empty()) {
            // Restore the relative order of surviving images, leaving newly
            // discovered rows in their original manifest positions.
            std::vector<size_t> saved;
            for (auto i : order) if (ranks[i] != size_t(-1)) saved.push_back(i);
            std::sort(saved.begin(), saved.end(), [&](size_t a, size_t b) { return ranks[a] < ranks[b]; });
            size_t pos = 0;
            for (auto &i : order) if (ranks[i] != size_t(-1)) i = saved[pos++];
        }
        list->previous.clear();
        on_close.connect([this] {
            list->previews.clear();
            list->verified.clear();
            list->input.records.clear();
            list->scan.sources.clear();
            rows->set_entries({});
        });
        place(summary, 80, 10, 630);
        place(rows, 12, 52, 700, 322);
        auto change = [this](int i) {
            if (i < 0 || size_t(i) >= order.size() || !list->verified.count(order[i])) return;
            if (!list->selected.erase(order[i])) list->selected.insert(order[i]);
            refresh(i);
        };
        rows->on_selected.connect([this](int i) { focus(i); });
        rows->on_activated.connect(change);
        toggle->on_click.connect([this, change] { change(rows->selected()); });
        place(toggle, 12, 382, 126);
        auto button = [&](Message text, int x, int y, int width, std::function<void()> action) {
            auto b = std::make_shared<ViewButton>(text);
            b->on_click.connect(std::move(action));
            place(b, x, y, width);
            return b;
        };
        button(tr("Include all"), 144, 382, 192, [this] {
            for (auto &item : list->verified) list->selected.insert(item.first);
            refresh(rows->selected());
        });
        button(tr("Clear"), 342, 382, 108, [this] { list->selected.clear(); refresh(rows->selected()); });
        for (int delta : {-1, 1}) button(delta < 0 ? "↑" : "↓", delta < 0 ? 456 : 512, 382, 50, [this, delta] {
            int i = rows->selected();
            if (i < 0 || size_t(i + delta) >= order.size()) return;
            std::swap(order[i], order[i + delta]);
            refresh(i + delta);
        });
        button(tr("Retry"), 568, 382, 144, [this] { retry(); })->set_enabled(!list->retryable.empty());
        if (!list->input.sources.empty()) button(tr("Choose base…"), 12, 428, 202, [this] {
            if (!current()) return;
            CollectionInput input;
            input.sources = list->input.sources;
            close();
            viewer.open_files0(std::move(input));
        });
        if (list->original) place(append, 222, 428, 184);
        place(open, 412, 428, 150);
        button(tr("Cancel"), 568, 428, 144, [this] { close(); });
        append->on_click.connect([this] { accept(true); });
        open->on_click.connect([this] { accept(false); });
        refresh(order.empty() ? -1 : 0);
        set_focused_widget(rows.get());
    }
    void on_paint(Painter &painter) override {
        Window::on_paint(painter);
        int i = rows->selected();
        if (i < 0 || size_t(i) >= order.size()) return;
        auto preview = list->previews.find(order[i]);
        if (preview != list->previews.end()) painter.draw_bitmap({ui_px(14), ui_px(8)}, preview->second);
    }
    void on_key_down(KeyEvent &event) override { if (event.keysym() == XK_Escape) close(); }
};

void ImageViewerWindow::review_import(const std::shared_ptr<Import> &list) {
    if (closing_ || confirm_->is_visible()) return;
    if (list->input.base && !list->input.base->current()) return (void)fail(tr("collection"), tr(PortableCollection::changed));
    if (!list->source_current()) return (void)fail(tr("collection"), tr("Source changed; review files again"));
    // Keep the direct, error-free CLI handoff automatic. Oversized lists can
    // still be trimmed in the same review as expanded folders.
    if (!list->committing && !list->scan.folders && list->input.sources.empty() && !list->original &&
        list->issues.empty() && list->previous.empty()) {
        size_t cost = Import::header;
        for (const auto &item : list->verified) cost += Import::per_file + item.second.path.size();
        if (cost <= CollectionInput::max_bytes)
            for (const auto &item : list->verified) list->approved.push_back(item.second);
    }
    if (!list->approved.empty()) {
        auto files = std::make_shared<Files>(std::move(list->approved));
        start_open(files->front().path, files, 0, OpenMode::Next, files->size());
        return;
    }
    list->ticket = worker_ticket();
    list->revision = worker_revision();
    library_window_ = std::make_shared<ProjectReview>(*this, list);
    library_window_->show();
}

bool ImageViewerWindow::open_comparison(const Collection &files) try {
    if (files.size() != 2) return fail(tr("comparison"), tr("Select exactly two images"));
    auto pair = std::make_shared<Files>();
    for (auto file : files) {
        Snapshot named, parent;
        if (!absolute(file.path) || !named.lookup(file.path) || !S_ISREG(named.info.st_mode) ||
            !parent.lookup(parent_path(file.path), true))
            return fail(file.path, tr("Comparison source unavailable"));
        if (!named.matches_choice(file)) return fail(file.path, tr("Comparison source changed; select again"));
        if (!pair->empty() && named.same_object(pair->front().pinned))
            return fail(file.path, tr("Both images refer to the same file"));
        if (!has_choice(file)) {
            file.version = named.token();
            file.parent = parent.token();
        }
        pair->push_back({std::move(file), named});
    }
    // Neither side may be skipped or replaced by collection navigation.
    return start_open(pair->front().path, pair, 0, OpenMode::Compare, 0, 0, {}, &pair->front().pinned);
} catch (const std::bad_alloc &) {
    return fail(tr("comparison"), tr("Not enough memory to open images"));
}

bool ImageViewerWindow::open_approved(const Collection &files) try {
    auto selection = std::make_shared<Files>();
    selection->reserve(files.size());
    for (const auto &file : files) selection->push_back({file, {}});
    return open_selection(selection, OpenMode::Selection);
} catch (const std::bad_alloc &) {
    return fail(current_label(), tr("Not enough memory for image collection"));
}

bool ImageViewerWindow::open_files(const std::vector<std::string> &paths) try {
    if (paths.empty()) return false;
    auto files = std::make_shared<Files>();
    files->reserve(paths.size());
    for (const auto &path : paths) files->push_back({{path, {}, {}}, {}});
    return open_selection(std::move(files), OpenMode::Paths);
} catch (const std::bad_alloc &) {
    return fail(paths.front(), tr("Not enough memory to confirm opening images"));
}

bool ImageViewerWindow::open_selection(std::shared_ptr<const Files> files, OpenMode mode) {
    if (files->empty()) return false;
    if (files->size() == 1) return start_open(files->front().path, files, 0);
    return start_open(files->front().path, files, 0, mode, files->size());
}

void ImageViewerWindow::cancel_open() {
    if (!loading_) return;
    const bool merging = loading_->layout || loading_->importing;
    ++worker_->generation;
    notice_ = loading_->clipboard_owner ? tr("Paste cancelled") : tr("Open cancelled");
    loading_.reset();
    navigation_pending_ = false;
    navigation_cursor_.clear();
    view_ = painted_;
    if (current_) {
        if (!merging) collection_cursor_ = current_->position;
        request_render();
    }
    update();
}

bool ImageViewerWindow::open_image(const std::string &input) {
    if (current_ && current_->single_choice && current_->single_choice->front().path == input)
        return start_open(input, current_->single_choice, 0);
    return start_open(input, nullptr, 0);
}

bool ImageViewerWindow::start_open(const std::string &input, std::shared_ptr<const Files> collection,
                                   size_t position, OpenMode mode, size_t remaining,
                                   unsigned long owner, std::string png, const Snapshot *required, bool approved,
                                   std::shared_ptr<Session> session, std::shared_ptr<Recovery> recovery) try {
    if (mode != OpenMode::Slide) stop_slides();
    if (closing_ || comparison_ || relocating_) return false;
    if (!worker_ || !worker_->started || worker_->stopping) return fail(input, tr("Image worker unavailable"));
    if (!owner && mode != OpenMode::Paths && (input.empty() || input.find('\0') != std::string::npos))
        return fail(input, tr("Invalid path"));
    if (exporting_ || confirm_->is_visible() || transforming() ||
        (resize_options_ && resize_options_->is_visible())) return false;
    // All file opens (arrows, thumbnails, reloads, drops and picker) pass here.
    // Keep the dirty state until a replacement actually reaches the canvas.
    const bool within = current_ && collection && (collection == current_->collection || mode == OpenMode::Reapprove);
    if ((pending_sync_ || (!within && (unsaved_ || collection_dirty_))) && !owner && !approved && !loading_) {
        confirm_discard([this, input, collection, position, mode, remaining, session, recovery, pinned = required != nullptr,
                         snapshot = required ? *required : Snapshot{}, ticket = worker_->generation.load()] {
            if (ticket == worker_->generation)
                start_open(input, collection, position, mode, remaining, 0, {}, pinned ? &snapshot : nullptr, true, session, recovery);
        });
        return true;
    }
    cancel_paste();
    recovery_only_ = false;
    notice_.clear();
    ++worker_->generation;
    ++worker_->index_generation;
    restart_index_ |= index_pending_;
    index_pending_ = false;
    navigation_pending_ = false;
    loading_.reset();
    view_ = painted_;
    is_dragging_ = false;
    cropping_ = selecting_ = false;
    auto doc = std::make_shared<Document>();
    if (required) {
        doc->expected = *required;
        doc->require_version = true;
    }
    doc->clipboard_owner = owner;
    doc->recovery = std::move(recovery);
    doc->png = std::move(png);
    if (!owner) doc->path = input.find('/') == std::string::npos ? "./" + input : input;
    doc->collection = std::move(collection);
    doc->position = position;
    doc->mode = mode;
    doc->remaining = remaining;
    observe_defaults(true);
    if (owner || mode == OpenMode::Paths || mode == OpenMode::Selection || doc->path != current_file_ ||
        mode == OpenMode::Next || mode == OpenMode::Previous || mode == OpenMode::Slide ||
        (doc->collection && current_ && position != current_->position)) {
        view_ = {};
    }
    if (!view_.local) {
        view_.fit = defaults_.values.fit;
        view_.zoom = defaults_.values.zoom;
    }
    view_.history = {};
    if (mode == OpenMode::Inspect) {
        session->ticket = worker_->generation.load();
        session->profile_generation = profile_generation_;
        session->edit_generation = edit_generation_;
        doc->inspection = std::move(session);
    } else if (mode == OpenMode::Resume) {
        doc->resumed_draft = std::move(session->draft);
        static_cast<Presentation &>(view_) = session->view;
        view_.local = true;
        doc->resumed_list = session->named;
        doc->report = session->report();
    }
    loading_ = std::move(doc);
    status_.clear();
    update();
    return request_render();
} catch (const std::bad_alloc &) {
    loading_.reset();
    view_ = painted_;
    return fail(input, tr("Not enough memory for image"));
}

bool ImageViewerWindow::request_render() try {
    const bool report = comparison_ && !comparison_->exports.empty();
    if (!worker_ || worker_->stopping || (!loading_ && !current_ && !report)) return false;
    auto &worker = *worker_;
    auto revision = ++worker.revision;
    auto job = std::make_unique<Worker::Job>();
    job->generation = worker.generation.load();
    job->revision = revision;
    job->document = loading_ ? loading_ : current_;
    job->opening = bool(loading_);
    job->restoring = loading_ && loading_->mode == OpenMode::Recover;
    if (!loading_ && !report) {
        const auto scale = view_.frame().resize;
        if (scale == painted_.frame().resize) job->resized = current_->resized;
        else if (worker.preview && worker.preview->view.frame().resize == scale) job->resized = worker.preview->resized;
    }
    job->view = view_;
    if (previewing_) job->view.pan_x = job->view.pan_y = 0;
    job->canvas = canvas_rect_;
    job->margin = ui_px(32);
    if (comparison_) {
        auto &pair = *comparison_;
        job->comparing = true;
        if (pair.rebase || (report && pair.layout.mode == PngComparison::Beside)) {
            job->raw_reference = pair.raw_reference;
            job->beside = pair.split;
            if (pair.split) job->canvas.width = std::max(1, job->canvas.width / 2);
        } else if (pair.split || pair.layout.mode != PngComparison::Beside) job->composite = pair.layout;
        job->view.zoom = pair.zoom;
        job->view.fit = pair.fit;
        job->view.pan_x = pair.x;
        job->view.pan_y = pair.y;
        job->peer = std::make_unique<Worker::Job>();
        auto &peer = *job->peer;
        peer.document = pair.reference;
        if (report) {
            pair.issue.clear();
            job->report = peer.report = pair.exports[pair.position];
            // Only reuse pixels from an already published pair. In-flight
            // jobs own private documents until both decodes have succeeded.
            auto document = [&](size_t index) {
                auto doc = std::make_shared<Document>();
                doc->collection = std::shared_ptr<const Files>(job->report, &job->report->files);
                doc->position = index;
                doc->path = (*doc->collection)[index].path;
                return doc;
            };
            job->document = pair.ready ? pair.ready->document : document(0);
            peer.document = pair.ready ? pair.ready->peer->document : document(1);
            job->view.history = {};
            job->opening = job->external_reference = true;
        }
        peer.rebase = pair.rebase;
        if (peer.rebase && pair.ready) peer.resized = pair.ready->peer->resized;
        peer.external_reference = report || pair.reference != current_;
        peer.pixels_only = bool(job->composite);
        peer.comparing = peer.opening = true;
        peer.generation = job->generation;
        peer.revision = revision;
        peer.canvas = job->canvas;
        peer.margin = job->margin;
        static_cast<Presentation &>(peer.view) = job->view;
        // Reserve both retained previews and the editor's immutable buffers
        // before allowing encoded input, stb scratch or either new surface.
        size_t used = surface_bytes(rendered_surface_);
        if (current_) used += pixel_bytes(current_->original);
        if (current_ && current_->resized) used += pixel_bytes(*current_->resized);
        if (pair.ready) used += surface_bytes(pair.ready->surface) + surface_bytes(pair.ready->peer->surface);
        constexpr size_t limit = 256u << 20;
        peer.budget = used < limit ? limit - used : 0;
    }
    pthread_mutex_lock(&worker.mutex);
    worker.pending.swap(job);
    auto discarded = std::move(worker.ready);
    pthread_cond_signal(&worker.wake);
    pthread_mutex_unlock(&worker.mutex);
    return true;
} catch (const std::bad_alloc &) {
    if (comparison_) end_comparison();
    loading_.reset();
    view_ = painted_;
    stop_slides();
    return fail(current_label(), tr("Not enough memory for preview"));
}

void ImageViewerWindow::receive_render() try {
    auto &worker = *worker_;
    eventfd_t count;
    while (eventfd_read(worker.fd, &count) < 0 && errno == EINTR) {}
    pthread_mutex_lock(&worker.mutex);
    auto job = std::move(worker.ready);
    auto index = std::move(worker.ready_index);
    auto audit = std::move(worker.ready_audit);
    auto output = std::move(worker.ready_export);
    auto recovery = std::move(worker.completed);
    pthread_mutex_unlock(&worker.mutex);
    while (recovery) {
        auto task = std::move(recovery);
        recovery = std::move(task->next);
        --outstanding_;
        if (task->finish) {
            try { task->finish(task->error); }
            catch (const std::bad_alloc &) { fail(tr("storage"), tr("Not enough memory to handle result")); }
            if (worker.stopping) return;
            continue;
        }
        auto *old = &failed_;
        while (*old && (*old)->record != task->record) old = &(*old)->next;
        if (*old) { auto removed = std::move(*old); *old = std::move(removed->next); }
        if (task->error) {
            task->next = std::move(failed_);
            failed_ = std::move(task);
        }
        if (failed_) {
            recovery_error_ = failed_->document || failed_->selection ? tr("Snapshot unconfirmed: ") : tr("Snapshot deletion unconfirmed: ");
            recovery_error_ += failed_->error == ENOSPC ? tr("No space or free slot") : viewer_error(failed_->error);
            recovery_error_ += tr(" · Resume to retry");
        } else recovery_error_.clear();
        update();
    }
    if (closing_ && !outstanding_) {
        closing_ = false;
        close();
        if (worker.stopping) return;
    }
    if (audit && audit->generation == worker.audit_generation) {
        auditing_ = false;
        completed_ = std::move(audit);
        apply_audit();
    }
    if (output) {
        exporting_.reset();
        if (output->journal.version.filesystem) scan_png();
        if (output->outcome == Export::Published) {
            if (current_ && current_->collection) full_audit_ = deferred_sync_ = true;
            else request_index();
        }
        if (output->outcome == Export::NotPublished && pending_sync_ == output) {
            pending_sync_.reset();
            update_title();
        }
        controls_.back()->set_text(pending_sync_ && pending_sync_ != output ? pending_sync_->retry_label() :
                                   comparison_ ? (comparison_->rebase ? tr("Save old PNG") : tr("Export pair…")) : tr("Save PNG copy"));
        if (output->generation == worker.generation && current_ == output->document &&
            (output->sheet || output->outcome != Export::Preparing || output->frame == painted_.frame())) {
            bool succeeded = false;
            if (output->wallpaper) {
                if (output->cancelled) notice_ = tr("Wallpaper cancelled");
                else if (!current_->detached() && !current_->matches_path()) fail(tr("Wallpaper"), tr("Source changed; reload first"));
                else if (output->error == EFBIG) fail(tr("Wallpaper"), tr("Resize first: maximum 8192 px per side and 32 MiB PNG"));
                else if (output->error) fail(tr("Wallpaper"), viewer_error(output->error));
                else if (!output->wallpaper->launch()) fail(tr("Wallpaper"), tr("Cannot start Settings"));
                else notice_ = tr("Confirm wallpaper in Settings");
            } else if (output->clipboard) {
                succeeded = finish_copy(output);
            } else if (output->pending()) {
                if (output->error) {
                    // Inspection and sync never re-encode the original frame.
                    if (!output->single) output->resized.reset();
                    pending_sync_ = output;
                    export_failed(*output, output->conflict ? output->conflict : output->outcome == Export::Unknown ?
                                  tr("PNG publication uncertain") : tr("PNG published but folder sync failed"));
                } else if (output->sheet || output->comparison) {
                    pending_sync_.reset();
                    update_title();
                    notice_ = (output->comparison ? tr("Saved comparison: ") : tr("Saved contact sheet: ")) + filename_only(output->target.path);
                    succeeded = true;
                } else if (output->outcome == Export::Published && current_->collection &&
                           current_->collection->at(current_->position).clipboard_image() &&
                           output->edit_generation == edit_generation_ && output->frame == painted_.frame()) {
                    pending_sync_.reset();
                    replace_png(output);
                    succeeded = true;
                } else {
                    pending_sync_.reset();
                    current_->recovered_unsaved = false;
                    current_->saved_frame = output->frame;
                    unsaved_ = output->edit_generation != edit_generation_ || !(output->frame == painted_.frame());
                    if (!unsaved_ && draft_.pending.erase(current_->position)) {
                        draft_.exported.insert(current_->position);
                        checkpoint_collection();
                    }
                    if (!current_->collection) checkpoint(!unsaved_);
                    update_title();
                    notice_ = (unsaved_ ? tr("Earlier PNG synced; newer edits unsaved: ") :
                               output->undo.phase ? tr("PNG replaced · undo in PNG log: ") : tr("Saved PNG copy: ")) +
                              filename_only(output->target.path);
                    succeeded = true;
                }
            } else if (output->cancelled) notice_ = tr("PNG export cancelled");
            else if (output->single && output->prepared && (output->destination_changed || (!output->conflict &&
                     (output->space_blocked || (!output->error && (output->recheck || !output->confirmed)))))) {
                review_export_space(output);
            }
            else if (output->conflict) export_failed(*output, output->conflict);
            else if (BatchExportJournal::classify(output->error) == BatchExportJournal::Failure::Quota)
                export_failed(*output, tr("Disk quota exceeded"));
            else if (output->error == ENOSPC) export_failed(*output, tr("No space left on device"));
            else if (output->error == EACCES) export_failed(*output, tr("Choose a separate writable PNG file"));
            else if (output->error == EAGAIN || output->error == EEXIST || output->error == ENOENT)
                export_failed(*output, tr("File or folder changed; copy not saved"));
            else export_failed(*output, viewer_error(output->error));

            if (succeeded && output->handoff && !output->proceed && output->outcome == Export::Published) {
                auto request = std::move(output->handoff);
                if (unsaved_ || output->edit_generation != request->edit || !transfer_current(*request))
                    fail(output->target.path, tr("Document changed; saved PNG not forwarded"));
                else {
                    request->files[request->active] = {{output->target.path, output->staged, output->target.parent}, {}};
                    send_transfer(std::move(request));
                }
            }
            if (succeeded && output->proceed) {
                if (output->outcome == Export::Published && unsaved_) confirm_discard(std::move(output->proceed));
                else output->proceed();
                if (worker.stopping) return;
            }
        }
        update();
        if (deferred_sync_ && !loading_) {
            deferred_sync_ = false;
            synchronize(true);
        }
    }
    if (index && index->generation == worker.index_generation.load() && index->directory == directory_ &&
        current_ && !current_->collection) {
        index_pending_ = false;
        if (index->failed) {
            stop_slides();
            drop_watch();
            if (!loading_) navigation_pending_ = false;
            fail(directory_, tr("Cannot read image folder"));
        } else {
            folder_images_.swap(index->entries);
            folder_order_.swap(index->order);
            // A replacement at the old path wins over a possible rename.
            if (!index->renamed.empty() && index->renamed != current_file_ &&
                displayed_.same_object(index->target)) {
                Snapshot named;
                if (refresh_blocked() || needs_resolution()) deferred_sync_ = true;
                else if (!named.lookup(current_file_) && errno == ENOENT &&
                    named.lookup(index->renamed) && named.same_object(displayed_)) {
                    current_file_ = index->renamed;
                    navigation_cursor_.clear();
                    set_title("SzpontView - " + filename_only(current_file_));
                    if (!navigation_pending_ && playback_ == Playback::Stopped) open_image(current_file_);
                }
            }
            layout_strip(true);
        }
    }
    if (index) worker.retire(index->entries);
    auto resume_navigation = [this] {
        if (!navigation_pending_ || loading_ || index_pending_) return;
        navigation_pending_ = false;
        if (playback_ != Playback::Stopped) step_slide(navigation_forward_, slide_manual_);
        else navigate(navigation_forward_);
    };
    if (!job || worker.stale(*job) || (job->report ?
        (!comparison_ || comparison_->exports.empty() || job->report != comparison_->exports[comparison_->position]) :
        job->document != (loading_ ? loading_ : current_))) {
        resume_navigation();
        return;
    }

    if (job->comparing) {
        if (!comparison_) return;
        auto &pair = *comparison_;
        if (job->report) {
            pair.issue = job->report->status();
            if (!pair.issue && job->error) pair.issue = job->error;
            if (pair.issue) {
                pair.moving_divider = is_dragging_ = false;
                pair.ready.reset();
            } else pair.ready = std::move(job);
            update();
            return;
        }
        if (!job->error && !pair.ready && job->peer->external_reference && !pair.reference->matches_path())
            job->error = tr("Comparison file changed before display");
        if (!job->error && !pair.ready && pair.launched_pair && !current_->matches_path()) {
            end_comparison();
            fail(current_label(), tr("Comparison source changed before display"));
            return;
        }
        if (job->error) {
            const auto &source = *job->peer->document;
            bool can_reload = pair.rebase && !pair.changed && !exporting_ && !pending_sync_ &&
                              !confirm_->is_visible() && source.matches_path();
            end_comparison();
            fail(source.path, job->error);
            if (can_reload) {
                confirm_->present(tr("Cannot preview edits"), job->error + tr("\nReload without edits and history?"),
                    tr("Reload raw"), [this, path = source.path, files = source.collection, position = source.position,
                                   expected = source.expected, ticket = worker_ticket()] {
                        if (session_current(ticket)) start_open(path, files, position,
                            current_->collection ? OpenMode::Reapprove : OpenMode::Exact, 0, 0, {}, &expected, true);
                    });
            }
            return;
        }
        const bool first = !pair.ready;
        pair.ready = std::move(job);
        if (first || pair.rebase) check_reference();
        update();
        return;
    }
    if (previewing_ && !job->error) {
        worker.preview = std::move(job);
        update();
        return;
    }
    const auto &doc = *job->document;
    const bool slide = loading_ && doc.mode == OpenMode::Slide;
    if (slide && (needs_resolution() || confirm_->is_visible() || closing_ || exporting_)) {
        stop_slides();
        return;
    }
    if ((doc.inspection || doc.importing) && !job->error) {
        loading_.reset();
        view_ = painted_;
        navigation_pending_ = false;
        update();
        if (doc.importing && doc.importing->clipboard) review_files(doc.importing);
        else if (doc.importing) review_import(doc.importing);
        else if (doc.inspection->draft.record) review_draft(doc.inspection);
        else if (!doc.inspection->missing.empty()) {
            auto session = doc.inspection;
            confirm_->present(tr("Missing images: ") + std::to_string(session->missing.size()),
                session->files[*session->missing.begin()].path + tr("\nMoved a folder with subfolders? Match relative paths."),
                tr("Repair tree"), [this, session] { choose_tree(session); },
                tr("Review files"), [this, session] { review_collection(session); });
        } else review_collection(doc.inspection);
        return;
    }
    // A queued result may have outlived a rename or an atomic replacement.
    // A view-only request, however, can always use the last good original.
    if (loading_ && doc.clipboard_owner && !job->error &&
        !X11Backend::instance().selection_current(doc.clipboard_owner)) job->error = tr("Clipboard changed");
    if (loading_ && doc.layout && doc.layout->selection_owner &&
        !X11Backend::instance().selection_current(doc.layout->selection_owner)) {
        retire_png(doc.path);
        job->error = tr("Clipboard changed");
    }
    if (loading_ && !doc.detached() && !job->error && !doc.matches_path()) {
        job->conflict = true;
        job->error = tr("File changed before display");
    }
    if (job->invalid_edit && doc.layout) job->error = tr("Cannot restore merged image edits");
    if (job->invalid_edit && doc.resumed_draft.record)
        job->error = tr("Image geometry incompatible; recovery kept for later");
    if (job->error) {
        worker.preview.reset();
        if (loading_) navigation_pending_ = false;
        if (current_ && !doc.require_version && !doc.layout) collection_cursor_ = current_->position;
        loading_.reset();
        view_ = painted_;
        is_dragging_ = false;
        if (doc.clipboard_owner || (doc.importing && doc.importing->clipboard)) fail(tr("Clipboard"), job->error);
        else if (doc.mode == OpenMode::Recover && !doc.recovered_source) fail(tr("Recovered image"), job->error);
        else fail(doc.path, job->error);
        if (job->restoring && !doc.restored) fail(tr("recovery"), tr("Cannot verify snapshot; kept for later"));
        if (slide) {
            // Never approve a replacement automatically. Keep the old canvas
            // and carry the error across the next asynchronous open.
            skipped_slides_ = tr("Skipped ") + std::to_string(++slide_errors_) + " · " +
                              filename_only(doc.path) + ": " + job->error;
            const size_t count = image_count();
            if (count && doc.remaining > 1) {
                load_slide((doc.position + (slide_forward_ ? 1 : count - 1)) % count, doc.remaining - 1);
                return;
            }
            stop_slides();
            status_ = tr("No more readable images · ") + skipped_slides_;
        } else if (job->conflict && !doc.layout && doc.mode != OpenMode::Compare) resolve_conflict(doc);
    } else {
        bool changed_dir = false;
        const bool opened = bool(loading_);
        const bool edited = transforming();
        if (loading_) {
            // A single explicit open keeps normal folder navigation after validation.
            const bool rebased = doc.mode == OpenMode::Rebase;
            if ((doc.mode == OpenMode::Exact || (rebased && !current_->collection)) && doc.collection && doc.collection->size() == 1 &&
                (!current_ || current_->collection != doc.collection)) {
                if (has_choice(doc.collection->front())) loading_->single_choice = doc.collection;
                loading_->collection.reset();
            }
            auto slash = doc.path.rfind('/');
            std::string directory = slash ? doc.path.substr(0, slash) : "/";
            // A conflict reload copies the selection to approve just one slot.
            // Keep the other thumbnails and their watch bindings intact.
            const bool reapproved = doc.mode == OpenMode::Reapprove || (rebased && doc.collection);
            changed_dir = !current_ || (doc.collection != current_->collection && !reapproved && !doc.layout) ||
                          (!doc.collection && directory != directory_);
            if (!doc.report.empty()) notice_ = doc.report;
            if (job->invalid_edit) {
                auto files = std::make_shared<Files>(*doc.collection);
                (*files)[doc.position].edit.reset();
                loading_->collection = std::move(files);
                notice_ = tr("Ignored edits: incompatible image geometry or memory limit");
            }
            if (doc.skipped) {
                if (!notice_.empty()) notice_ += " · ";
                notice_ += tr("Unreadable images: ") + std::to_string(doc.skipped);
            }
            if (changed_dir || (current_ && !current_->collection)) checkpoint(true);
            // Remember only successful, explicit presentations. Use the final
            // decoded slot (navigation may have skipped unreadable entries).
            if (changed_dir || doc.layout) slot_views_.clear();
            else if (current_ && current_->collection && current_->position != doc.position) {
                if (painted_.local)
                    slot_views_.insert_or_assign(current_->position, SlotView{current_file_, displayed_.token(), painted_});
                else slot_views_.erase(current_->position);
            }
            if (changed_dir) {
                merge_undo_.reset();
                draft_ = std::move(loading_->resumed_draft);
                collection_dirty_ = !draft_.pending.empty();
            }
            if (reapproved && !rebased) draft_.pending.erase(doc.position);
            if (job->invalid_edit) draft_.pending.erase(doc.position);
            current_file_ = doc.path;
            if (changed_dir) {
                stop_monitor();
                folder_order_.clear();
                worker.retire(folder_images_);
            } else if (reapproved) {
                problems_.erase(doc.position);
                invalidate_tile(doc.position);
                full_audit_ = deferred_sync_ = true;
            }
            directory_ = doc.detached() ? std::string{} : std::move(directory);
            if (changed_dir || doc.mode == OpenMode::Resume) opened_list_ = doc.resumed_list;
            current_ = std::move(loading_);
            current_->resized = std::move(job->resized);
            if (doc.restored) {
                current_->recovered_unsaved = true;
                edit_generation_ = doc.restored_generation;
            } else {
                ++edit_generation_;
                if (!doc.clipboard_owner) current_->saved_frame = job->view.frame();
            }
            collection_cursor_ = doc.position;
            unsaved_ = doc.detached();
            // Keep the last file identity protected against export over it.
            if (!unsaved_) displayed_ = observed_ = doc.expected;
            else deferred_sync_ = false;
            if (rebased) {
                current_->saved_frame = Frame::original(doc.original.oriented_size());
                unsaved_ = !(job->view.frame() == current_->saved_frame);
                if (doc.collection) {
                    draft_.pending.insert(doc.position);
                    collection_dirty_ = true;
                }
                notice_ = tr("Edits transferred · save the session or collection to keep them");
            }
            missing_ = false;
            navigation_cursor_.clear();
            status_.clear();
            if (current_->layout) finish_layout(*current_->layout);
            update_title();
        } else if (edited) {
            if (current_->collection) {
                // Published worker snapshots (audit, export, profile save) are immutable.
                auto files = std::make_shared<Files>(*current_->collection);
                auto &entry = (*files)[current_->position];
                entry.edit = collection_edit(job->view.history);
                if (!has_choice(entry)) {
                    entry.pinned = current_->expected;
                    entry.version = current_->expected.token();
                    entry.parent = current_->source_parent;
                }
                current_->collection = std::move(files);
                draft_.pending.insert(current_->position);
                draft_.exported.erase(current_->position);
                collection_dirty_ = true;
            }
            ++edit_generation_;
            current_->resized = std::move(job->resized);
            // A recovered copy has no durable baseline of its own yet, even
            // when Undo takes it back to the original file's orientation.
            unsaved_ = current_->recovered_unsaved || !(job->view.frame() == current_->saved_frame);
        }
        const bool moved = painted_.fit != job->view.fit || painted_.zoom != job->view.zoom ||
                           painted_.pan_x != job->view.pan_x || painted_.pan_y != job->view.pan_y;
        painted_ = view_ = job->view;
        if (doc.collection) {
            if (edited || opened || moved) checkpoint();
        } else if (edited || (opened && (doc.detached() || doc.mode == OpenMode::Rebase))) {
            checkpoint(!unsaved_ && !pending_sync_);
        }
        rendered_offset_ = job->offset;
        if (selecting_ && (rendered_bounds_.x != job->bounds.x || rendered_bounds_.y != job->bounds.y ||
                           rendered_bounds_.width != job->bounds.width || rendered_bounds_.height != job->bounds.height))
            selecting_ = false; // A pending zoom changed the coordinate system mid-drag.
        rendered_bounds_ = job->bounds;
        rendered_surface_ = std::move(job->surface);
        if (slide) awaiting_paint_ = playback_ == Playback::Playing;
        if (edited) update_title();
        if (opened) {
            if (auto layout = std::move(current_->layout)) {
                if (!layout->retire_png.empty()) retire_png(layout->retire_png);
                if (layout->proceed) { layout->proceed(); return; }
            }
            auto saved = slot_views_.find(doc.position);
            if (!view_.local && doc.collection && saved != slot_views_.end() &&
                saved->second.path == doc.path && ViewerProfile::exact(displayed_.token(), saved->second.version)) {
                static_cast<Presentation &>(view_) = saved->second.presentation;
                request_render();
            }
            update_defaults_button();
            for (size_t i = 0; i < strip_.size(); ++i) {
                auto &tile = strip_[i];
                if (tile.path == current_file_ && tile.ready && !tile.version.matches(displayed_)) {
                    invalidate_tile(first_tile_ + i);
                    break;
                }
            }
            layout_strip(true);
            if (doc.mode == OpenMode::Compare) {
                navigation_pending_ = false;
                auto pair = std::make_unique<Comparison>();
                pair->launched_pair = true;
                pair->reference = std::make_shared<Document>();
                auto &reference = *pair->reference;
                reference.collection = doc.collection;
                reference.position = 1;
                const auto &entry = doc.collection->at(1);
                reference.path = entry.path;
                reference.expected = entry.pinned;
                reference.require_version = true;
                pair->label = filename_only(entry.path);
                show_comparison(std::move(pair));
            }
        }
        update();
        if (changed_dir && !doc.detached()) {
            poll_timer_ = Application::instance()->set_interval(2000, [this] { synchronize(false); });
            deferred_sync_ = false;
            synchronize(false);
        }
    }
    if (deferred_sync_) {
        deferred_sync_ = false;
        synchronize(true);
    }
    if (restart_index_ && !loading_) {
        restart_index_ = false;
        if (!index_pending_) request_index();
    }
    resume_navigation();
} catch (const std::bad_alloc &) {
    if (comparison_) end_comparison();
    loading_.reset();
    view_ = painted_;
    stop_slides();
    fail(current_label(), tr("Not enough memory to display image"));
}

void ImageViewerWindow::review_change() try {
    if (!current_ || refresh_blocked() || profile_busy_) return;
    if (pending_sync_) return resolve_sync({});
    Document source;
    source.path = current_file_;
    source.collection = current_->collection ? current_->collection : current_->single_choice;
    source.position = current_->position;
    resolve_conflict(source);
} catch (const std::bad_alloc &) { fail(current_label(), tr("Not enough memory to review changes")); }

void ImageViewerWindow::confirm_rebase(bool keep) try {
    if (!comparison_ || !comparison_->rebase || exporting_ || confirm_->is_visible() ||
        (picker_ && picker_->is_visible())) return;
    if (pending_sync_) return resolve_sync({});
    auto &pair = *comparison_;
    check_reference();
    if (!pair.ready || !pair.reviewed || pair.changed || worker_->stale(*pair.ready)) return;
    auto &peer = *pair.ready->peer;
    auto size = peer.document->original.oriented_size();
    auto dimensions = [](PngSize s) { return std::to_string(s.width) + "×" + std::to_string(s.height); };
    Message message = tr("Source: ") + dimensions(pair.rebase->reference) + " → " + dimensions(size);
    if (keep) {
        message += tr(" · Result: ") + dimensions(peer.view.frame().region().size);
        if (!(size == pair.rebase->reference) && peer.view.frame().cropped(size))
            message += tr("\nConfirm the proportional crop shown in B.");
    } else message += tr("\nDiscard the previous edits and history?");
    confirm_->present(keep ? tr("Apply preview B?") : tr("Reload without edits?"), message, keep ? tr("Apply") : tr("Reload"),
        [this, keep, ticket = worker_ticket()] {
            if (!session_current(ticket) || !comparison_ || !comparison_->rebase || exporting_ || pending_sync_) return;
            try {
                auto &pair = *comparison_;
                check_reference();
                if (pair.changed || !pair.ready || worker_->stale(*pair.ready)) return;
                auto &doc = *pair.reference;
                auto files = std::make_shared<Files>(*doc.collection);
                if (keep) {
                    auto edit = std::make_shared<SessionEdit>();
                    const auto &history = pair.ready->peer->view.history;
                    edit->reference = doc.original.oriented_size();
                    edit->cursor = history.cursor;
                    edit->frames.assign(history.states.begin(), history.states.begin() + history.last + 1);
                    (*files)[doc.position].edit = std::move(edit);
                }
                auto path = doc.path;
                auto position = doc.position;
                auto expected = doc.expected;
                end_comparison();
                // Reopen against both pinned identities. The normal open path
                // checks again after decoding and immediately before commit.
                start_open(path, files, position, keep ? OpenMode::Rebase :
                           current_->collection ? OpenMode::Reapprove : OpenMode::Exact, 0, 0, {}, &expected, true);
            } catch (const std::bad_alloc &) { fail(current_label(), tr("Not enough memory to apply edits")); }
        });
} catch (const std::bad_alloc &) { fail(current_label(), tr("Not enough memory to review edits")); }

void ImageViewerWindow::resolve_conflict(const Document &doc) {
    stop_slides();
    if (exporting_ || confirm_->is_visible() || worker_->stopping) return;
    // A second conflict during reload must still refer to the committed list.
    const auto files = doc.mode == OpenMode::Reapprove || doc.mode == OpenMode::Rebase ? current_->collection : doc.collection;
    const auto position = doc.position;
    Snapshot latest, parent;
    if (!latest.lookup(doc.path) || !S_ISREG(latest.info.st_mode) ||
        !parent.lookup(parent_path(doc.path), true)) {
        fail(doc.path, tr("Image unavailable; showing last image"));
        return;
    }
    bool replaced = files && !latest.matches_identity((*files)[position]);
    const bool live = current_ && !current_->detached() && current_file_ == doc.path && current_->position == position &&
                      files == (current_->collection ? current_->collection : current_->single_choice);
    auto edit = live ? collection_edit(painted_.history) : files ? (*files)[position].edit : nullptr;
    if (edit && current_ && (live || files == current_->collection) && !pending_sync_) {
        confirm_->present(replaced ? tr("Image or folder replaced") : tr("Image changed"),
            filename_only(doc.path) + (live ? tr("\nCompare the old view with edits on the new source?") :
                                             tr("\nCompare the new source before and after saved edits?")),
            tr("Preview edits"), [this, files, position, path = doc.path, latest, parent, edit, live, ticket = worker_ticket()] {
                if (!session_current(ticket) || refresh_blocked() || pending_sync_) return;
                try {
                    auto pair = std::make_unique<Comparison>();
                    pair->rebase = edit;
                    pair->raw_reference = !live;
                    pair->reference = std::make_shared<Document>();
                    auto &source = *pair->reference;
                    source.path = path;
                    source.expected = latest;
                    source.require_version = true;
                    source.position = position;
                    auto approved = files ? std::make_shared<Files>(*files) : std::make_shared<Files>(1);
                    auto &entry = (*approved)[position];
                    entry = {{path, latest.token(), parent.token()}, latest, entry.base};
                    source.collection = std::move(approved);
                    show_comparison(std::move(pair));
                } catch (const std::bad_alloc &) {
                    end_comparison();
                    fail(path, tr("Not enough memory to compare images"));
                }
            }, tr("Skip"), [this, position] { if (current_->collection) collection_cursor_ = position; });
        return;
    }
    // Pin the revision offered by this dialog. A second write while it is
    // visible must trigger a new decision, even on filesystems without tokens.
    auto reload = [this, files, position, path = doc.path, latest, parent, remaining = doc.remaining,
                   ticket = worker_->generation.load()] {
        if (worker_->stopping || worker_->generation != ticket) return;
        try {
            auto approved = files;
            if (files) {
                auto updated = std::make_shared<Files>(*files);
                (*updated)[position] = {{path, latest.token(), parent.token()}, latest};
                approved = std::move(updated);
            }
            const bool active = files && current_ && files == current_->collection;
            if (active) collection_cursor_ = position;
            const bool initial = files && !active && remaining > 0;
            start_open(path, approved, position, active ? OpenMode::Reapprove : initial ? OpenMode::Next : OpenMode::Exact,
                       initial ? remaining : 0, 0, {}, &latest);
        } catch (const std::bad_alloc &) {
            fail(path, tr("Not enough memory to reload image"));
        }
    };
    auto skip = [this, files, position, remaining = doc.remaining, path = doc.path] {
        if (files && current_ && files == current_->collection) {
            // The next arrow starts beyond this slot; leave the canvas intact.
            collection_cursor_ = position;
        } else if (files && remaining > 1) {
            // No frame from this selection has been committed yet.
            size_t next = (position + 1) % files->size();
            start_open((*files)[next].path, files, next, OpenMode::Next, remaining - 1);
            return;
        }
        fail(path, tr("Skipped changed image"));
    };
    confirm_->present(replaced ? tr("Image or folder replaced") : tr("Image changed"),
                      doc.path + (files && (*files)[position].edit ? tr("\nReload without the previous edits?") :
                                  replaced ? tr("\nLoad this replacement?") : tr("\nLoad the newer version?")),
                      tr("Reload"), std::move(reload), tr("Skip"), std::move(skip));
}

bool ImageViewerWindow::slides_blocked() const {
    return !current_ || current_->detached() || needs_resolution() || refresh_blocked() ||
           profile_busy_ || (batch_window_ && batch_window_->is_visible()) || !worker_available();
}

void ImageViewerWindow::cancel_slide_timer() {
    if (slide_timer_) Application::instance()->cancel_timer(slide_timer_);
    slide_timer_ = 0;
    awaiting_paint_ = false;
}

void ImageViewerWindow::stop_slides() {
    if (playback_ == Playback::Stopped) return;
    cancel_slide_timer();
    playback_ = Playback::Stopped;
    navigation_pending_ = false;
    if (loading_ && loading_->mode == OpenMode::Slide) cancel_open();
    play_button_->set_text(tr("Play F6"));
    update();
}

void ImageViewerWindow::toggle_slides() {
    if (playback_ == Playback::Playing) {
        cancel_slide_timer();
        navigation_pending_ = false;
        playback_ = Playback::Paused;
        if (loading_) cancel_open();
        play_button_->set_text(tr("Resume F6"));
    } else {
        if (needs_resolution()) { fail(current_label(), tr("Save changes before starting slideshow")); return; }
        if (slides_blocked() || navigation_pending_) return;
        if (!image_count() && !index_pending_) { fail(directory_, tr("No images in folder")); return; }
        if (playback_ == Playback::Stopped) {
            skipped_slides_.clear();
            slide_errors_ = 0;
        }
        playback_ = Playback::Playing;
        play_button_->set_text(tr("Pause F6"));
        awaiting_paint_ = true;
    }
    update();
}

ViewerPreferences ImageViewerWindow::current_preferences() const {
    return {view_.fit, view_.fit ? 1.f : view_.zoom, slide_seconds_, loop_slides_, playback_forward_};
}

bool ImageViewerWindow::defaults_blocked() const {
    return refresh_blocked() || defaults_busy_ || outstanding_ || profile_busy_ || is_dragging_ ||
           previewing_ || receiving_files_ || pending_sync_ || (batch_window_ && batch_window_->is_visible()) ||
           (current_ && (view_.fit != painted_.fit || view_.zoom != painted_.zoom ||
                         view_.pan_x != painted_.pan_x || view_.pan_y != painted_.pan_y));
}

void ImageViewerWindow::update_defaults_button() {
    if (defaults_busy_) return;
    if (!view_.local && !local_delay_ && !local_loop_ && !local_direction_) defaults_review_ = false;
    defaults_button_->set_text(!defaults_error_.empty() ? tr("Defaults !") :
                               defaults_review_ ? tr("Review…") : tr("Defaults…"));
}

void ImageViewerWindow::observe_defaults(bool opening) {
    if (!worker_available() || closing_ || defaults_busy_ ||
        (!opening && defaults_blocked())) return;
    ViewerPreferencesJournal probe;
    probe.run(DefaultsAction::Observe, defaults_, {}, {}, defaults_retry_ || bool(pending_defaults_));
    // Keep an explicitly reviewed intent available for retry/discard until a
    // complete, committed profile is visible again. A local cleanup error
    // still requires an explicit sync even after the intent has disappeared.
    if (pending_defaults_ && (!probe.actual || pending_defaults_->cleanup)) return;
    if (probe.actual || !probe.error.empty()) {
        // An open needs the latest baseline immediately, but must not queue
        // a render for the document it is about to replace.
        if (opening) defaults_deferred_ = true;
        finish_defaults(probe, DefaultsAction::Observe);
        update();
    }
    if (!opening && defaults_deferred_ && !defaults_retry_ && !defaults_.damaged) {
        apply_defaults();
        update();
    }
}

void ImageViewerWindow::apply_defaults() {
    defaults_deferred_ = false;
    const auto &p = defaults_.values;
    const auto before = current_preferences();
    if (!view_.local && (before.fit != p.fit || before.zoom != p.zoom || view_.pan_x || view_.pan_y)) {
        view_.fit = p.fit;
        view_.zoom = p.zoom;
        view_.pan_x = view_.pan_y = 0;
        if (current_) request_render();
        else painted_ = view_;
    }
    if (!local_delay_) slide_seconds_ = p.seconds;
    if (!local_loop_) loop_slides_ = p.loop;
    if (!local_direction_) playback_forward_ = p.forward;
    delay_button_->set_text(tr("Delay ") + std::to_string(slide_seconds_) + "s");
    loop_button_->set_text(loop_slides_ ? tr("Loop on") : tr("Loop off"));
    direction_button_->set_text(playback_forward_ ? tr("Forward") : tr("Reverse"));
    if (slide_timer_ && before.seconds != slide_seconds_) {
        cancel_slide_timer();
        awaiting_paint_ = true;
    }
}

void ImageViewerWindow::read_defaults() {
    ViewerPreferencesJournal first;
    first.error = first.run(DefaultsAction::Start, defaults_, {}, {});
    if (!first.pending) return finish_defaults(first, DefaultsAction::Start);
    // Upgrade only after releasing the read locks. Retry pins the exact
    // record even if another viewer completed the operation in between.
    ViewerPreferencesJournal recovery;
    recovery.error = recovery.run(DefaultsAction::Retry, defaults_, {}, first.pending);
    finish_defaults(recovery.actual ? recovery : first, DefaultsAction::Start);
}

void ImageViewerWindow::finish_defaults(const ViewerPreferencesJournal &task, DefaultsAction action) {
    const bool reviewed_intent = pending_defaults_.has_value();
    pending_defaults_ = task.pending;
    const bool observing = action == DefaultsAction::Observe;
    const bool saved = action == DefaultsAction::Save || action == DefaultsAction::Reset;
    // Keep a failed write visible until an explicit reload, even if polling
    // has already picked up the winning writer's values for new images.
    const bool repair = observing && !defaults_error_.empty() && !defaults_retry_ && !defaults_.damaged &&
                        !reviewed_intent;
    if (!repair) defaults_error_ = task.error;
    defaults_retry_ = !repair && !task.error.empty() && (observing || action == DefaultsAction::Start);
    if (task.actual && task.error.empty() && !task.pending) {
        auto previous = defaults_.values;
        defaults_ = *task.actual;
        if (defaults_.damaged) {
            defaults_.values = previous;
            defaults_error_ = tr("Invalid viewer preferences · Defaults to review");
        } else {
            const auto &p = defaults_.values;
            if (action != DefaultsAction::Start && action != DefaultsAction::Save &&
                ((view_.local && (previous.fit != p.fit || previous.zoom != p.zoom)) ||
                 (local_delay_ && previous.seconds != p.seconds) || (local_loop_ && previous.loop != p.loop) ||
                 (local_direction_ && previous.forward != p.forward))) defaults_review_ = true;
            if (action == DefaultsAction::Start || (!defaults_deferred_ && !defaults_blocked())) apply_defaults();
            else defaults_deferred_ = true;
            if (!observing && action != DefaultsAction::Start && defaults_error_.empty()) {
                notice_ = (saved ? tr("Saved defaults: ") : tr("Reloaded defaults: ")) + defaults_.values.describe();
            }
        }
    }
    if (!observing && !defaults_error_.empty()) notice_.clear();
    update_defaults_button();
}

void ImageViewerWindow::show_defaults() {
    if (defaults_blocked() || !worker_available()) return;
    stop_slides();
    observe_defaults();
    auto reload = [this] { save_defaults(DefaultsAction::Reload); };
    auto reset = [this] { save_defaults(DefaultsAction::Reset); };
    if (pending_defaults_) {
        if (pending_defaults_->cleanup) {
            confirm_->present(tr("Defaults journal sync"), defaults_error_ + tr("\nRetry directory sync or reload the account."),
                              tr("Retry sync"), [this] { save_defaults(DefaultsAction::Retry); }, tr("Reload"), reload);
            return;
        }
        auto review = [this, reload] {
            confirm_->present(tr("Review pending defaults"), tr("Reload the account or discard only this intent?\n") +
                              tr("Discard keeps the settings currently on disk."), tr("Reload"), reload, tr("Discard intent"),
                              [this] { save_defaults(DefaultsAction::Discard); });
        };
        confirm_->present(tr("Pending viewer defaults"), defaults_error_ + tr("\nRequested: ") + pending_defaults_->desired.describe(),
                          tr("Retry"), [this] { save_defaults(DefaultsAction::Retry); }, tr("Review…"), review);
        return;
    }
    if (defaults_.damaged) {
        confirm_->present(tr("Invalid viewer preferences"), tr("Reload or replace the damaged profile with system defaults?\n") +
                          ViewerPreferences{}.describe(), tr("Reload"), reload, tr("Reset"), reset);
        return;
    }
    if (!defaults_error_.empty()) {
        confirm_->present(tr("Viewer defaults"), defaults_error_ + tr("\nReload the account settings before saving."),
                          tr("Reload"), reload);
        return;
    }
    if (view_.local || local_delay_ || local_loop_ || local_direction_) {
        Message fields;
        if (view_.local) fields += tr(" Zoom/pan");
        if (local_delay_) fields += tr(" Delay");
        if (local_loop_) fields += tr(" Loop");
        if (local_direction_) fields += tr(" Direction");
        confirm_->present(defaults_review_ ? tr("Account defaults changed") : tr("Local viewer settings"),
                          tr("Local:") + fields + tr("\nCurrent: ") + current_preferences().describe() +
                          tr("\nAccount: ") + defaults_.values.describe(), tr("Keep local…"), [this] {
            defaults_review_ = false;
            update_defaults_button();
            manage_defaults();
        }, tr("Use account"), [this] {
            view_.local = local_delay_ = local_loop_ = local_direction_ = false;
            if (current_ && current_->collection) slot_views_.erase(current_->position);
            apply_defaults();
            painted_.local = false;
            update_defaults_button();
            update();
        });
        return;
    }
    manage_defaults();
}

void ImageViewerWindow::manage_defaults() {
    auto desired = current_preferences();
    confirm_->present(tr("Defaults for new images"), tr("Saved: ") + defaults_.values.describe() +
                      tr("\nCurrent: ") + desired.describe() + tr("\nSystem: ") + ViewerPreferences{}.describe(),
                      tr("Save current"), [this, desired] { save_defaults(DefaultsAction::Save, desired); },
                      tr("Reset"), [this] { save_defaults(DefaultsAction::Reset); });
}

void ImageViewerWindow::save_defaults(DefaultsAction action, ViewerPreferences desired) {
    auto task = std::make_shared<ViewerPreferencesJournal>();
    defaults_busy_ = true;
    defaults_button_->set_text(action == DefaultsAction::Reload ? tr("Reading…") : tr("Saving…"));
    dispatch([task, base = defaults_, previous = pending_defaults_, desired, action] {
        task->error = task->run(action, base, desired, previous);
        return 0;
    }, [this, task, action](int error) {
        defaults_busy_ = false;
        if (error) task->error = tr("Viewer defaults publication unconfirmed");
        finish_defaults(*task, action);
        update();
    });
}

void ImageViewerWindow::change_delay() {
    local_delay_ = true;
    const auto &delays = ViewerPreferences::delays;
    auto next = std::upper_bound(std::begin(delays), std::end(delays), slide_seconds_);
    slide_seconds_ = next == std::end(delays) ? delays[0] : *next;
    delay_button_->set_text(tr("Delay ") + std::to_string(slide_seconds_) + "s");
    if (slide_timer_) {
        cancel_slide_timer();
        awaiting_paint_ = true;
        update();
    }
}

void ImageViewerWindow::toggle_loop() {
    local_loop_ = true;
    loop_slides_ = !loop_slides_;
    loop_button_->set_text(loop_slides_ ? tr("Loop on") : tr("Loop off"));
}

void ImageViewerWindow::step_slide(bool forward, bool manual) {
    if (loading_) return; // One decode at a time, even on key repeat.
    cancel_slide_timer();
    if (slides_blocked()) { stop_slides(); return; }
    if (index_pending_) {
        navigation_pending_ = true;
        navigation_forward_ = forward;
        slide_manual_ = manual;
        return;
    }
    const size_t count = image_count();
    const size_t cursor = image_cursor();
    // If the current file vanished, its insertion point is the next slot.
    const bool present = cursor < count && (current_->collection || image_path(cursor) == current_file_);
    const size_t edge = forward ? cursor + present : cursor;
    const size_t remaining = loop_slides_ || manual ? count - present : (forward ? count - edge : edge);
    if (!remaining) {
        stop_slides();
        notice_ = count ? tr("End of slideshow") : tr("No images in folder");
        if (slide_errors_) notice_ += " · " + skipped_slides_;
        update();
        return;
    }
    slide_forward_ = forward;
    load_slide(forward ? edge % count : (edge + count - 1) % count, remaining);
}

void ImageViewerWindow::load_slide(size_t position, size_t remaining) {
    // start_open freezes the directory index until completion. Each failed
    // candidate consumes one slot, even in loop mode.
    if (slides_blocked() || !start_open(image_path(position), current_->collection, position,
                                       OpenMode::Slide, remaining)) stop_slides();
}

void ImageViewerWindow::navigate(bool forward) try {
    if (playback_ != Playback::Stopped) { step_slide(forward, true); return; }
    if (exporting_ || confirm_->is_visible() || transforming() || (resize_options_ && resize_options_->is_visible())) return;
    if ((loading_ && loading_->detached()) || (!loading_ && current_ && current_->detached())) return;
    // During selection the worker owns the provisional path and collection.
    // Queue input until both can be committed with the first good frame.
    if (loading_ && (loading_->mode == OpenMode::Paths || loading_->mode == OpenMode::Selection ||
                     loading_->mode == OpenMode::Inspect || loading_->mode == OpenMode::Resume ||
                     !current_ || loading_->collection != current_->collection)) {
        navigation_pending_ = true;
        navigation_forward_ = forward;
        return;
    }
    if (current_ && current_->collection) {
        const auto &images = *current_->collection;
        if (images.size() == 1) return;
        const auto cursor = (collection_cursor_ + (forward ? 1 : images.size() - 1)) % images.size();
        // Stop before wrapping onto the displayed image, even after rapid key repeats.
        size_t distance = forward ? current_->position + images.size() - cursor
                                  : cursor + images.size() - current_->position;
        size_t remaining = distance % images.size();
        if (start_open(images[cursor].path, current_->collection, cursor,
                       forward ? OpenMode::Next : OpenMode::Previous, remaining ? remaining : 1) && loading_)
            collection_cursor_ = cursor;
        return;
    }
    // Navigation can precede the very first frame. Do not replace the live
    // directory watch until a document in the new folder actually succeeds.
    const auto &cursor = loading_ ? loading_->path :
                         navigation_cursor_.empty() ? current_file_ : navigation_cursor_;
    if (cursor.empty()) return;
    auto slash = cursor.rfind('/');
    std::string directory = slash ? cursor.substr(0, slash) : "/";
    if (directory != directory_ || index_pending_) {
        navigation_pending_ = true;
        navigation_forward_ = forward;
        return;
    }
    if (folder_images_.empty()) { fail(directory, tr("No images in folder")); return; }
    auto begin = folder_images_.begin(), end = folder_images_.end();
    auto it = forward ? folder_images_.upper_bound(cursor) : folder_images_.lower_bound(cursor);
    if (forward && it == end) it = begin;
    if (!forward) it = std::prev(it == begin ? end : it);
    // Advance past a broken entry on the next click without changing the displayed image.
    if (open_image(*it) && loading_) navigation_cursor_ = *it;
} catch (const std::bad_alloc &) {
    fail(directory_, tr("Not enough memory to navigate folder"));
}

void ImageViewerWindow::next_image() { navigate(true); }
void ImageViewerWindow::prev_image() { navigate(false); }

void ImageViewerWindow::drop_watch() {
    ++worker_->audit_generation;
    pthread_mutex_lock(&worker_->mutex);
    auto pending = std::move(worker_->pending_audit);
    auto ready = std::move(worker_->ready_audit);
    pthread_mutex_unlock(&worker_->mutex);
    recovery_tick_ = 0;
    auditing_ = audit_again_ = full_audit_ = false;
    watched_slots_.clear();
    dirty_slots_.clear();
    completed_.reset();
    departures_.clear();
    moves_.clear();
    watches_.clear();
    if (watch_fd_ < 0) return;
    Application::instance()->unwatch_fd(watch_fd_);
    ::close(watch_fd_);
    watch_fd_ = -1;
}

void ImageViewerWindow::stop_monitor() {
    invalidate_strip();
    problems_.clear();
    deferred_sync_ = false;
    ++worker_->index_generation;
    index_pending_ = false;
    restart_index_ = false;
    drop_watch();
    auto *app = Application::instance();
    if (poll_timer_) app->cancel_timer(poll_timer_);
    if (refresh_timer_) app->cancel_timer(refresh_timer_);
    poll_timer_ = refresh_timer_ = 0;
    folder_ = {};
}

void ImageViewerWindow::drain_events() try {
    char buffer[4096];
    bool lost = false;
    bool relevant = !current_->collection;
    // Bound each callback so a busy directory cannot starve the X11 connection.
    for (int batch = 0; batch < 8 && !lost; ++batch) {
        ssize_t n = read(watch_fd_, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) { lost = true; break; }
        size_t left = static_cast<size_t>(n);
        while (left >= sizeof(inotify_event)) {
            inotify_event event;
            memcpy(&event, buffer + n - left, sizeof(event));
            left -= sizeof(event);
            if (event.len > left || (event.mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_DELETE_SELF |
                                                   IN_MOVE_SELF | IN_UNMOUNT))) {
                lost = true;
                break;
            }
            if (current_->collection && !(event.mask & IN_ISDIR)) {
                auto dir = watches_.find(event.wd);
                const char *name = buffer + n - left;
                if (event.len && !memchr(name, 0, event.len)) { lost = true; break; }
                if (dir == watches_.end() || !event.len) {
                    // A new watch can fire before the worker publishes its index.
                    relevant = full_audit_ = true;
                } else {
                    auto path = dir->second + (dir->second == "/" ? "" : "/") + name;
                    auto range = watched_slots_.equal_range(path);
                    const bool selected = range.first != range.second;
                    relevant |= selected;
                    for (auto it = range.first; !full_audit_ && it != range.second; ++it) {
                        dirty_slots_.insert(it->second);
                        if (dirty_slots_.size() >= Audit::max_dirty) full_audit_ = true;
                    }
                    if (selected && event.cookie && (event.mask & IN_MOVED_FROM)) {
                        if (departures_.size() >= 512) departures_.clear();
                        departures_[event.cookie] = path;
                    } else if (event.cookie && (event.mask & IN_MOVED_TO)) {
                        auto from = departures_.find(event.cookie);
                        if (from != departures_.end()) {
                            relevant = full_audit_ = true;
                            if (moves_.size() >= 512) moves_.clear();
                            moves_[from->second] = path;
                            departures_.erase(from);
                        }
                    }
                }
            }
            left -= event.len;
        }
        if (left) lost = true;
    }
    if (lost) drop_watch();
    else if (!relevant) return;
    if (!current_->collection) invalidate_strip();
    if (!refresh_timer_) {
        refresh_timer_ = Application::instance()->set_timeout(140, [this] {
            refresh_timer_ = 0;
            synchronize(true);
        });
    }
} catch (const std::bad_alloc &) {
    drop_watch(); // polling will rebuild the instance
}

void ImageViewerWindow::rename_sources() {
    stop_slides();
    if (profile_busy_ || !worker_available() || closing_ || exporting_ || pending_sync_ ||
        (batch_window_ && batch_window_->is_visible())) return;
    if (pending_profile_) return resolve_profile(false);
    if (!refresh_blocked(true)) review_rename();
}

bool ImageViewerWindow::rename_parent(const std::string &path, Snapshot &parent) {
    return Relocation::clean(path) && Relocation::directory(parent_path(path), parent) && parent.version.filesystem;
}

bool ImageViewerWindow::capture_rename(Session &session) {
    if (!current_ || current_->detached() || draft_.deferred || !profile_base_) return false;
    session.named = opened_list_;
    session.view = painted_;
    if (current_->collection) {
        session.files = *current_->collection;
        session.active = current_->position;
        session.files[session.active].pinned = displayed_;
    } else {
        session.files.push_back({{current_file_, displayed_.token(), current_->source_parent}, displayed_});
        session.files.front().edit = collection_edit(painted_.history);
    }
    for (auto &file : session.files) if (!absolute(file.path)) return false;
    return true;
}

void ImageViewerWindow::follow_rename(const Session &before, const Session &after) {
    if (!current_ || current_->detached()) return;
    std::map<std::string, size_t> moved;
    for (size_t i = 0; i < before.files.size(); ++i)
        if (before.files[i].path != after.files[i].path) moved.emplace(before.files[i].path, i);
    auto follow = [&](Entry &entry) {
        auto path = entry.path;
        if (!absolute(path)) return false;
        auto it = moved.find(path);
        if (it == moved.end()) return false;
        const auto &old = before.files[it->second];
        const auto &next = after.files[it->second];
        if (entry.pinned.info.st_mode && !entry.pinned.matches(old.pinned)) return false;
        if (entry.version.inode && (!old.pinned.matches_token(entry.version) ||
            old.version.changes != entry.version.changes)) return false;
        Snapshot parent;
        parent.version = old.parent;
        if (entry.parent.inode && !parent.matches_token(entry.parent)) return false;
        auto edit = entry.edit;
        entry = next;
        entry.edit = std::move(edit);
        return true;
    };
    if (current_->collection) {
        auto files = std::make_shared<Files>(*current_->collection);
        for (size_t i = 0; i < files->size(); ++i) {
            auto &entry = (*files)[i];
            if (!follow(entry)) continue;
            problems_.erase(i);
            auto view = slot_views_.find(i);
            if (view != slot_views_.end()) {
                view->second.path = entry.path;
                view->second.version = entry.version;
            }
        }
        current_->collection = files;
        merge_undo_.reset();
    }
    Entry active{{current_file_, displayed_.token(), current_->source_parent}, displayed_};
    if (follow(active)) {
        current_file_ = current_->path = active.path;
        current_->source_parent = active.parent;
        current_->expected = displayed_ = observed_ = active.pinned;
        current_->single_choice.reset();
        directory_ = parent_path(active.path);
        navigation_cursor_.clear();
        missing_ = false;
    }
    if (comparison_ && comparison_->exports.empty() && comparison_->reference != current_) {
        auto &reference = *comparison_->reference;
        Entry other{{reference.path, reference.expected.token(), reference.source_parent}, reference.expected};
        if (follow(other)) {
            reference.path = other.path;
            reference.expected = other.pinned;
            reference.source_parent = other.parent;
            if (reference.collection) {
                reference.collection = std::make_shared<Files>(1, other);
                comparison_->label = filename_only(other.path);
            }
        }
    }
    check_reference();
    drop_watch();
    invalidate_strip();
    if (!current_->collection) request_index();
    layout_strip(true);
    synchronize(false);
    if (current_->collection || unsaved_ || current_->recovery) checkpoint();
    update_title();
}

void ImageViewerWindow::choose_tree(std::shared_ptr<Session> saved) try {
    stop_slides();
    if (refresh_blocked() || profile_busy_ || !worker_available()) return;
    if (pending_profile_) return resolve_profile(false);
    if (saved && (!session_current(saved->ticket) || saved->profile_generation != profile_generation_ ||
                  saved->edit_generation != edit_generation_)) return;
    if (!saved && (!current_ || !current_->collection)) {
        fail(tr("collection"), tr("Open a collection or use Resume to repair a saved list"));
        return;
    }
    auto job = std::make_shared<Relocation>();
    job->saved = saved;
    job->original = saved ? std::shared_ptr<const Files>(saved, &saved->files) : current_->collection;
    auto &task = *job->task;
    task.action = ProfileTask::Action::Save;
    task.ticket = worker_ticket();
    task.generation = profile_generation_;
    task.base = profile_base_;
    task.session->named = saved ? saved->named : opened_list_;
    task.session->edit_generation = edit_generation_;
    if (task.session->named.slot >= 0) task.operation = Library::Update;
    else if (!task.base) { fail(tr("collection"), tr("Cannot verify saved list; retry Resume")); return; }
    const auto &issues = saved ? saved->missing : problems_;
    const auto &files = *job->original;
    auto common = parent_path(files[issues.empty() ? 0 : *issues.begin()].path);
    auto include = [&](const std::string &path) {
        while (common != "/" && common != "." && path.compare(0, common.size() + 1, common + '/'))
            common = parent_path(common);
    };
    if (issues.empty()) {
        for (const auto &file : files) include(file.path);
    } else {
        for (size_t i : issues) include(files[i].path);
    }

    auto window = std::make_shared<ViewerWindow>(584, 202, tr("Repair collection tree"));
    window->set_app_id("szpontview");
    auto place = [&](std::shared_ptr<Widget> widget, int x, int y, int width) {
        window->place_control(widget, x, y, width, 32);
    };
    auto source = std::make_shared<TextBox>(common);
    auto target = std::make_shared<TextBox>();
    auto hint = std::make_shared<ViewLabel>(tr("Enter absolute folders. Subfolder names and image order are preserved."));
    auto preview = std::make_shared<ViewButton>(tr("Check paths"));
    auto cancel = std::make_shared<ViewButton>(tr("Cancel"));
    place(std::make_shared<ViewLabel>(tr("Old folder")), 12, 12, 110);
    place(source, 124, 12, 448);
    place(std::make_shared<ViewLabel>(tr("New folder")), 12, 54, 110);
    place(target, 124, 54, 448);
    place(hint, 12, 96, 560);
    place(cancel, 330, 150, 110);
    place(preview, 450, 150, 122);
    cancel->on_click.connect([dialog = window.get()] { dialog->close(); });
    preview->on_click.connect([this, job, source, target, hint, dialog = window.get()] {
        job->from = source->text();
        job->to = target->text();
        for (auto path : {&job->from, &job->to}) {
            while (path->size() > 1 && path->back() == '/') path->pop_back();
            if (!Relocation::clean(*path) || job->from == job->to)
                return hint->set_text(tr("Use two different absolute paths without //, . or .. components."));
        }
        dialog->close();
        run_tree(job, false);
    });
    window->set_focused_widget(target.get());
    library_window_ = window;
    window->show();
} catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to repair paths")); }

void ImageViewerWindow::run_tree(const std::shared_ptr<Relocation> &job, bool publish) try {
    auto task = job->task;
    if (refresh_blocked() || profile_busy_ || pending_profile_ || !session_current(task->ticket) ||
        task->generation != profile_generation_ || task->session->edit_generation != edit_generation_ ||
        (!job->saved && (!current_ || current_->collection != job->original))) {
        fail(tr("collection"), tr("View changed; review paths again"));
        return;
    }
    task->revision = worker_revision();
    task->session->active = job->saved ? job->saved->active : current_->position;
    task->session->view = job->saved ? job->saved->view : static_cast<const Presentation &>(painted_);
    dispatch([job, publish] { return publish ? job->publish() : job->preview(); },
        [this, job, task, publish](int error) {
            relocating_ = profile_busy_ = false;
            update();
            const bool current = session_current(task->ticket) && task->generation == profile_generation_ &&
                !refresh_blocked() && task->session->edit_generation == edit_generation_ &&
                (job->saved || (current_ && current_->collection == job->original));
            auto &session = *task->session;
            if (error) {
                if (publish && task->repair && error != EBUSY && error != ENOENT)
                    return finish_profile(task, error);
                fail(tr("collection"), !publish ? tr("Cannot verify new folder; use a real directory without links") :
                    error == EBUSY || error == ENOENT ? tr("Paths changed; review tree again") :
                    tr("Save not confirmed; reopen the saved collection to verify"));
                return;
            }
            if (!publish) {
                if (!current) return;
                auto summary = std::to_string(session.repaired) + tr(" matched · ") + std::to_string(job->missing) +
                    tr(" missing · ") + std::to_string(job->changed) + tr(" changed · ") +
                    std::to_string(job->ambiguous) + tr(" ambiguous\n") + job->from + " → " + job->to;
                if (!session.repaired) {
                    confirm_->present(tr("No safe matches"), summary, tr("Try again"), [this, job] { choose_tree(job->saved); });
                    return;
                }
                const auto target = session.named.slot < 0 ? tr("Resume list") : session.named.name;
                confirm_->present(tr("Replace ") + target + "?", summary + tr("\nSave ") + std::to_string(session.files.size()) +
                    (job->saved ? tr(" entries. Unmatched paths stay unchanged.") : tr(" open entries, view and edits.")),
                    tr("Save matches"), [this, job] { run_tree(job, true); },
                    tr("Change folders"), [this, job] { choose_tree(job->saved); });
                return;
            }
            // Update profile baselines without opening a new document over the canvas.
            task->repair = false;
            finish_profile(task, 0);
            if (!current) return;
            notice_ = tr("Saved repaired paths: ") + std::to_string(session.repaired);
            if (job->saved) {
                if (!current_) {
                    if (session.named.slot < 0) resume_collection();
                    else save_collection(false, Library::Open, session.named);
                } else notice_ += tr(" · Reopen the collection to view");
                return;
            }
            auto files = std::make_shared<Files>(std::move(session.files));
            auto &active = (*files)[current_->position];
            const bool moved = !session.skipped.count(current_->position);
            if (moved) {
                current_file_ = current_->path = active.path;
                directory_ = parent_path(active.path);
                current_->source_parent = active.parent;
            }
            current_->collection = files;
            collection_saved();
            drop_watch();
            for (auto it = problems_.begin(); it != problems_.end();) {
                if (!session.skipped.count(*it)) it = problems_.erase(it);
                else ++it;
            }
            update_title();
            layout_strip(false);
            check_collection(false);
        });
    if (publish) task->generation = ++profile_generation_;
    relocating_ = profile_busy_ = true;
    update();
} catch (const std::bad_alloc &) { fail(tr("collection"), tr("Not enough memory to check paths")); }

void ImageViewerWindow::check_collection(bool notified) {
    full_audit_ |= !notified;
    if (completed_) apply_audit();
    if (auditing_ || completed_) { audit_again_ |= notified; return; }
    if (watch_fd_ < 0) {
        watch_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (watch_fd_ >= 0) Application::instance()->watch_fd(watch_fd_, [this] { drain_events(); });
    }
    auto audit = std::make_unique<Audit>();
    audit->files = current_->collection;
    audit->generation = ++worker_->audit_generation;
    if (!full_audit_ && !dirty_slots_.empty() && moves_.empty()) {
        audit->targets.assign(dirty_slots_.begin(), dirty_slots_.end());
    } else {
        // Poll even unwatched slots. Limit expensive rename recovery for
        // persistent deletions to every fifth sweep unless a move was seen.
        audit->search_missing = !moves_.empty() || problems_.empty() || recovery_tick_ == 0;
        recovery_tick_ = (recovery_tick_ + 1) % 5;
        // A recycled UI descriptor must never retarget an in-flight audit.
        if (watch_fd_ >= 0) audit->fd = fcntl(watch_fd_, F_DUPFD_CLOEXEC, 0);
        audit->hints.swap(moves_);
    }
    full_audit_ = false;
    dirty_slots_.clear();
    auditing_ = true;
    audit_again_ = false;
    pthread_mutex_lock(&worker_->mutex);
    worker_->pending_audit.swap(audit);
    pthread_cond_signal(&worker_->wake);
    pthread_mutex_unlock(&worker_->mutex);
}

bool ImageViewerWindow::refresh_blocked(bool allow_comparison) const {
    if (relocating_) return true;
    if (project_ || writing_list_ || transfer_busy_ || (transfer_window_ && transfer_window_->is_visible())) return true;
    if (comparison_ && (!allow_comparison || comparison_->rebase || !comparison_->exports.empty() || !comparison_->ready)) return true;
    return closing_ || cropping_ || loading_ || exporting_ || pasting_ || confirm_->is_visible() || transforming() ||
           (sheet_window_ && sheet_window_->is_visible()) || (library_window_ && library_window_->is_visible()) ||
           (resize_options_ && resize_options_->is_visible()) || (picker_ && picker_->is_visible());
}

void ImageViewerWindow::apply_audit() {
    if (refresh_blocked()) {
        deferred_sync_ = true;
        return;
    }
    auto audit = std::move(completed_);
    if (audit->failed || !current_ || !current_->collection) return;
    if (current_->collection != audit->files) {
        check_collection(false);
        return;
    }
    if (!audit->targets.empty()) {
        bool repaint = false;
        for (size_t pos : audit->targets) {
            bool changed = audit->problems.count(pos);
            if (changed == bool(problems_.count(pos))) continue;
            if (changed) problems_.insert(pos);
            else problems_.erase(pos);
            invalidate_tile(pos);
            repaint = true;
        }
        if (repaint) {
            request_tile();
            update();
        }
        if (audit_again_ || full_audit_) check_collection(true);
        return;
    }
    // An old directory may still exist after its last slot moved elsewhere.
    // Recreate the instance if a watch disappeared from the live set.
    bool obsolete_watch = std::any_of(watches_.begin(), watches_.end(), [&](const auto &watch) {
        return !audit->watches.count(watch.first);
    });
    watches_.swap(audit->watches);
    watched_slots_.swap(audit->slots);
    std::shared_ptr<Files> updated;
    for (const auto &[pos, entry] : audit->relocated) {
        const auto &old = (*audit->files)[pos];
        Snapshot named;
        struct stat st{};
        if (!lstat(old.path.c_str(), &st) || errno != ENOENT || !named.lookup(entry.path) ||
            !named.matches_identity(entry)) {
            audit->problems.insert(pos);
            continue;
        }
        if (!entry.accepts(named)) audit->problems.insert(pos);
        if (!updated) updated = std::make_shared<Files>(*audit->files);
        (*updated)[pos] = entry;
    }
    if (updated) {
        // Replace only metadata. Keep the decoded pixels, history, pan, zoom,
        // dirty state and the independent arrow cursor at their original slots.
        current_->collection = updated;
        checkpoint_collection();
        current_file_ = current_->path = (*updated)[current_->position].path;
        directory_ = parent_path(current_file_);
        update_title();
        layout_strip(false);
    }
    if (problems_ != audit->problems) {
        problems_.swap(audit->problems);
        for (size_t i = 0; i < strip_.size(); ++i) {
            size_t pos = first_tile_ + i;
            if (problems_.count(pos) != audit->problems.count(pos)) invalidate_tile(pos);
        }
        request_tile();
        update();
    }
    if (obsolete_watch) drop_watch();
    if (updated) full_audit_ = true;
    if (obsolete_watch || audit_again_ || updated) check_collection(true);
}

void ImageViewerWindow::synchronize(bool notified) try {
    if (directory_.empty() || worker_->stopping || !current_ || current_->detached()) return;
    if (comparison_ && comparison_->rebase) check_reference();
    if (refresh_blocked()) { deferred_sync_ |= notified; return; }
    notified |= deferred_sync_;
    deferred_sync_ = false;
    if (current_->collection) {
        // The audit already validates pinned versions. Retry failed decodes
        // without checking healthy thumbnails twice.
        if (!notified) {
            for (auto &tile : strip_) if (!tile.surface.pixman_image()) tile.checked = false;
            request_tile();
        }
        check_collection(notified);
        return;
    }
    if (!notified) {
        for (auto &tile : strip_) tile.checked = false;
        request_tile();
    }
    Snapshot folder;
    if (!folder.lookup(directory_, true)) {
        stop_slides();
        ++worker_->index_generation;
        index_pending_ = false;
        if (!current_->collection) navigation_pending_ = false;
        drop_watch();
        folder_order_.clear();
        worker_->retire(folder_images_);
        layout_strip(false);
        if (!missing_) fail(current_label(), tr("Folder unavailable; showing last image"));
        missing_ = true;
        return;
    }
    if (!folder.same_object(folder_)) drop_watch();
    const bool needs_watch = watch_fd_ < 0;
    if (needs_watch) {
        int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd >= 0) {
            if (inotify_add_watch(fd, directory_.c_str(), watch_mask) < 0) ::close(fd);
            else {
                watch_fd_ = fd;
                Application::instance()->watch_fd(fd, [this] { drain_events(); });
            }
        }
    }
    // Arm before enumerating. A change during the scan queues another pass.
    // A fallback tick must not repeatedly cancel a slow but valid scan.
    bool rescan = notified || !folder.matches(folder_) ||
                  (!index_pending_ && (needs_watch || !folder.version.filesystem));
    folder_ = folder;
    if (notified || strip_.empty()) layout_strip(false);
    if (rescan && !current_->collection) request_index();

    Snapshot now;
    if (!now.lookup(current_file_)) {
        if (!missing_ && !index_pending_ && errno == ENOENT) request_index();
        if (!missing_) fail(current_label(), tr("File removed or unavailable; showing last image"));
        missing_ = true;
        return;
    }
    if (!missing_ && now.matches(observed_) && (now.version.filesystem || !notified)) return;
    // Don't let a background reload preempt a slide or reset its deadline.
    if (playback_ != Playback::Stopped) return;
    // Remember even a failed revision to avoid decoding a corrupt file every tick.
    observed_ = now;
    missing_ = false;
    if (needs_resolution() || painted_.history.last) {
        if (!now.matches(displayed_)) fail(current_label(), tr("Source changed; F5: review edits · Ctrl+S: save old PNG"));
        return;
    }
    start_open(current_file_, current_->collection ? current_->collection : current_->single_choice,
               current_->position);
} catch (const std::bad_alloc &) {
    drop_watch();
    fail(directory_, tr("Not enough memory to refresh folder"));
}

void ImageViewerWindow::zoom_comparison(double factor) {
    auto &pair = *comparison_;
    is_dragging_ = false;
    if (factor == 0 || factor == 1) {
        pair.fit = factor == 0;
        pair.zoom = 1;
        pair.x = pair.y = 0;
    } else pair.zoom = std::clamp(pair.zoom * factor, 0.1, 16.0);
    request_render();
}

void ImageViewerWindow::zoom_in() {
    if (comparison_) return zoom_comparison(1.25);
    view_.local = true;
    view_.fit = false;
    view_.zoom *= 1.25f;
    if (view_.zoom > 10.0f) view_.zoom = 10.0f;
    request_render();
}

void ImageViewerWindow::zoom_out() {
    if (comparison_) return zoom_comparison(0.8);
    view_.local = true;
    view_.fit = false;
    view_.zoom /= 1.25f;
    if (view_.zoom < 0.1f) view_.zoom = 0.1f;
    request_render();
}

void ImageViewerWindow::zoom_fit() {
    if (comparison_) return zoom_comparison(0);
    view_.local = true;
    view_.fit = true;
    view_.pan_x = 0;
    view_.pan_y = 0;
    request_render();
}

void ImageViewerWindow::zoom_actual() {
    if (comparison_) return zoom_comparison(1);
    view_.local = true;
    view_.fit = false;
    view_.zoom = 1.0f;
    view_.pan_x = 0;
    view_.pan_y = 0;
    request_render();
}

bool ImageViewerWindow::transforming() const {
    return current_ && !loading_ && view_.history != painted_.history;
}

void ImageViewerWindow::cancel_transform() {
    if (!transforming()) return;
    view_ = painted_;
    notice_ = tr("Transformation cancelled");
    request_render(); // invalidate even a completed result waiting in the event queue
    update();
}

void ImageViewerWindow::update_title() {
    if (!current_) { set_title("SzpontView"); return; }
    set_title("SzpontView - " + (current_->restored ? tr("Recovered copy") : current_label()) +
              (collection_dirty_ ? tr(" (unsaved list edits)") : unsaved_ ? tr(" (unsaved)") : "") + (!pending_sync_ ? "" : pending_sync_->outcome == Export::Unknown ?
              tr(" (PNG export unresolved)") : tr(" (PNG sync pending)")));
}

void ImageViewerWindow::rotate_90() {
    edit_orientation(Edit::Right);
}

void ImageViewerWindow::toggle_crop() {
    stop_slides();
    if (!current_ || worker_->stopping || (!cropping_ && refresh_blocked())) return;
    cropping_ = !cropping_;
    is_dragging_ = selecting_ = false;
    status_.clear();
    notice_.clear();
    update();
}

void ImageViewerWindow::update_crop(Point point) {
    const auto region = painted_.frame().region();
    const auto &bounds = rendered_bounds_;
    // Include both endpoint pixels. At reduced zoom the last display cell
    // covers the remainder of the source, including its final row/column.
    auto axis = [](int a, int b, int origin, int span, int pixels, int &start, int &length) {
        const int low = std::clamp(std::min(a, b) - origin, 0, span - 1);
        const int high = std::clamp(std::max(a, b) - origin, 0, span - 1);
        start = int64_t(low) * pixels / span;
        const int end = span >= pixels ? int64_t(high) * pixels / span + 1 :
                        int64_t(high + 1) * pixels / span;
        length = end - start;
    };
    axis(crop_anchor_.x, point.x - canvas_rect_.x, bounds.x, bounds.width, region.size.width,
         selection_.x, selection_.size.width);
    axis(crop_anchor_.y, point.y - canvas_rect_.y, bounds.y, bounds.height, region.size.height,
         selection_.y, selection_.size.height);
    selection_.x += region.x;
    selection_.y += region.y;
    update();
}

void ImageViewerWindow::History::push(const Frame &frame) {
    if (cursor + 1 == states.size()) {
        std::move(states.begin() + 1, states.end(), states.begin());
        --cursor;
    }
    states[++cursor] = frame;
    last = cursor;
}

void ImageViewerWindow::edit_orientation(Edit edit) {
    stop_slides();
    if (!current_ || loading_ || pasting_ || exporting_ || worker_->stopping || confirm_->is_visible() ||
        (resize_options_ && resize_options_->is_visible()) || (picker_ && picker_->is_visible())) return;
    auto &history = view_.history;
    const auto previous = view_.frame();
    const auto before = previous.transform;
    auto next = previous;
    auto &after = next.transform;
    const auto full = previous.resize.size.oriented(before);
    switch (edit) {
    case Edit::Undo:
        if (!history.cursor) return;
        next = history.states[--history.cursor];
        break;
    case Edit::Redo:
        if (history.cursor == history.last) return;
        next = history.states[++history.cursor];
        break;
    case Edit::Left:
        after = before.counterclockwise();
        break;
    case Edit::Right:
        after = before.clockwise();
        break;
    case Edit::Horizontal:
        after.flip_x = !after.flip_x;
        break;
    case Edit::Vertical:
        after.flip_y = !after.flip_y;
        break;
    case Edit::Reset: next = Frame::original(current_->original.oriented_size()); break;
    case Edit::Crop:
        if (!selection_.fits(full)) return;
        if (!(selection_.size == full)) next.crop = selection_.oriented(full, before.inverse());
        break;
    }
    cropping_ = selecting_ = false;
    if (edit != Edit::Undo && edit != Edit::Redo) {
        if (next == previous) { update(); return; }
        history.push(next);
    }

    // Unmap the centre-relative displacement, then map it into the new axes.
    double x = before.flip_x ? -view_.pan_x : view_.pan_x;
    double y = before.flip_y ? -view_.pan_y : view_.pan_y;
    if (before.transpose != after.transpose) std::swap(x, y);
    view_.pan_x = after.flip_x ? -x : x;
    view_.pan_y = after.flip_y ? -y : y;
    if (!(previous.resize == next.resize) || !(previous.crop == next.crop)) {
        view_.local = true;
        view_.fit = true;
        view_.pan_x = view_.pan_y = 0;
    }
    is_dragging_ = false;
    notice_.clear();
    status_.clear();
    request_render();
    update();
}

size_t ImageViewerWindow::image_count() const {
    if (!current_ || current_->detached()) return 0;
    return current_->collection ? current_->collection->size() : folder_order_.size();
}

size_t ImageViewerWindow::image_cursor() const {
    if (current_->collection) return current_->position;
    auto it = std::lower_bound(folder_order_.begin(), folder_order_.end(), current_file_,
                               [](const auto *path, const auto &name) { return *path < name; });
    return it - folder_order_.begin();
}

const std::string &ImageViewerWindow::image_path(size_t position) const {
    return current_->collection ? (*current_->collection)[position].path : *folder_order_[position];
}

void ImageViewerWindow::invalidate_tile(size_t position) {
    size_t slot = position - first_tile_;
    if (slot >= strip_.size()) return;
    if (tile_pending_ && pending_tile_ == position) {
        ++thumbnails_->generation;
        tile_pending_ = false;
    }
    auto &tile = strip_[slot];
    tile.surface = {};
    tile.version = {};
    tile.ready = tile.checked = false;
}

void ImageViewerWindow::invalidate_strip() {
    if (thumbnails_) ++thumbnails_->generation;
    tile_pending_ = false;
    strip_.clear();
    update();
}

void ImageViewerWindow::layout_strip(bool reveal) try {
    const size_t count = image_count();
    const int available = std::max(0, height() - toolbar_rect_.bottom());
    const int panel = count && available >= ui_px(160) && width() >= ui_px(60) ? ui_px(92) : 0;
    strip_rect_ = {0, height() - panel, width(), panel};
    const int old_height = canvas_rect_.height;
    canvas_rect_ = {0, toolbar_rect_.bottom(), width(), available - panel};
    if (old_height != canvas_rect_.height) request_render();
    if (!panel) { invalidate_strip(); return; }

    // Keep only the visible page (at most 32 * 192 * 128 * 4 = 3 MiB).
    const size_t slots = std::clamp(width() / ui_px(112), 1, 32);
    const size_t visible = std::min(count, slots);
    const int cell = width() / int(slots);
    active_tile_ = image_cursor();
    if (reveal && (active_tile_ < first_tile_ || active_tile_ >= first_tile_ + visible))
        first_tile_ = active_tile_ > visible / 2 ? active_tile_ - visible / 2 : 0;
    first_tile_ = std::min(first_tile_, count - visible);

    std::vector<Thumbnail> page;
    page.reserve(visible);
    for (size_t i = 0; i < visible; ++i) {
        const auto &path = image_path(first_tile_ + i);
        auto existing = std::find_if(strip_.begin(), strip_.end(), [&](const auto &t) { return t.path == path; });
        if (cell == tile_width_ && existing != strip_.end()) page.push_back(std::move(*existing));
        else {
            page.emplace_back();
            page.back().path = path;
        }
    }
    invalidate_strip();
    tile_width_ = cell;
    strip_.swap(page);
    request_tile();
} catch (const std::bad_alloc &) {
    invalidate_strip();
}

void ImageViewerWindow::request_tile() try {
    if (comparison_ || tile_pending_ || !thumbnails_ || !thumbnails_->started || thumbnails_->stopping) return;
    // A single replaceable job: fill empty slots before probing cached versions.
    auto it = strip_.end();
    for (auto tile = strip_.begin(); tile != strip_.end(); ++tile) {
        if (problems_.count(first_tile_ + (tile - strip_.begin()))) {
            tile->ready = tile->checked = true;
            continue;
        }
        if (!tile->ready) { it = tile; break; }
        if (!tile->checked && it == strip_.end()) it = tile;
    }
    if (it == strip_.end()) return;
    auto &worker = *thumbnails_;
    auto job = std::make_unique<Worker::Job>();
    job->thumbnail = true;
    job->generation = worker.generation.load();
    job->canvas = {0, 0, std::min(192, tile_width_ - ui_px(12)), std::min(128, ui_px(60))};
    job->document = std::make_shared<Document>();
    job->tile_position = first_tile_ + (it - strip_.begin());
    pending_tile_ = job->tile_position;
    if (current_->single_choice && it->path == current_file_) {
        job->document->collection = current_->single_choice;
    } else {
        job->document->collection = current_->collection;
        job->document->position = job->tile_position;
    }
    job->document->path = it->path;
    job->validate = it->ready;
    job->document->expected = it->version;
    pthread_mutex_lock(&worker.mutex);
    worker.pending.swap(job);
    pthread_cond_signal(&worker.wake);
    pthread_mutex_unlock(&worker.mutex);
    tile_pending_ = true;
} catch (const std::bad_alloc &) {
    // Retry on the next monitor tick, without disturbing the main image.
    tile_pending_ = false;
}

void ImageViewerWindow::receive_tile() {
    auto &worker = *thumbnails_;
    eventfd_t count;
    while (eventfd_read(worker.fd, &count) < 0 && errno == EINTR) {}
    pthread_mutex_lock(&worker.mutex);
    auto job = std::move(worker.ready);
    pthread_mutex_unlock(&worker.mutex);
    if (!job || worker.stale(*job)) return;
    tile_pending_ = false;
    const auto &doc = *job->document;
    size_t slot = job->tile_position - first_tile_;
    if (slot < strip_.size() && strip_[slot].path == doc.path) {
        auto &tile = strip_[slot];
        bool valid = !job->error && doc.matches_path();
        if (valid && !job->unchanged) {
            tile.version = doc.expected;
            tile.surface = std::move(job->surface);
            tile.ready = true;
            update();
        } else if (!valid && !tile.ready) {
            tile.ready = true;
            update();
        }
        tile.checked = true;
    }
    request_tile();
}

void ImageViewerWindow::select_tile(size_t position) {
    if (position >= image_count() || exporting_ || pasting_ || confirm_->is_visible()) return;
    const auto &path = image_path(position);
    const size_t slot = position - first_tile_;
    const Snapshot *required = slot < strip_.size() && strip_[slot].surface.pixman_image()
                               ? &strip_[slot].version : nullptr;
    const bool single = current_->single_choice && path == current_file_;
    if (start_open(path, single ? current_->single_choice : current_->collection,
                   single ? 0 : position, OpenMode::Exact, 0, 0, {}, required) && loading_) {
        if (current_->collection) collection_cursor_ = position;
        else navigation_cursor_ = path;
    }
}

void ImageViewerWindow::paint_strip(Painter &painter) {
    if (!strip_rect_.height) return;
    auto &theme = current_theme();
    painter.fill_rect(strip_rect_, theme.surface());
    for (size_t i = 0; i < strip_.size(); ++i) {
        const auto &tile = strip_[i];
        const int x = int(i) * tile_width_, y = strip_rect_.y;
        Rect preview{x, y + ui_px(5), tile_width_, ui_px(60)};
        if (tile.surface.pixman_image()) {
            painter.draw_bitmap({x + (tile_width_ - tile.surface.width()) / 2,
                                 preview.y + (preview.height - tile.surface.height()) / 2}, tile.surface);
        } else {
            painter.draw_text(preview, tile.ready ? "×" : "…", theme.default_font(),
                              tile.ready ? theme.danger() : theme.text_secondary(), TextAlignment::Center);
        }
        const bool active = current_->collection ? first_tile_ + i == active_tile_ : tile.path == current_file_;
        const bool changed = problems_.count(first_tile_ + i);
        Rect label{x + ui_px(5), preview.bottom(), tile_width_ - ui_px(10), ui_px(22)};
        painter.push_clip(label);
        painter.draw_text(label, (changed ? "! " : "") + filename_only(tile.path), theme.caption_font(),
                          changed ? theme.danger() : active ? theme.accent() : theme.text_secondary(), TextAlignment::Center);
        painter.pop_clip();
        painter.draw_rect({x + 1, y + 1, tile_width_ - 2, strip_rect_.height - 2},
                          active ? theme.accent() : theme.surface_border());
    }
}

void ImageViewerWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    selecting_ = false;
    language_changed(polish());
    layout_strip(true);
    request_render();
}

void ImageViewerWindow::language_changed(bool pl) {
    int pad = ui_px(8), x = pad, y = pad;
    int row = ThemeManager::instance().control_height();
    // Break rows at the same places in both languages. A new caption must
    // not move the canvas under a crop drag or supersede a worker revision.
    int reserved = pad;
    for (size_t i = 0; i < controls_.size(); ++i) {
        const bool wide = i + 1 == controls_.size() || i + 1 == compare_button_ || controls_[i] == recovery_button_;
        const bool compact = i == 3 || i == 4;
        int slot = ui_px(compact ? 34 : wide || i == 23 || i >= compare_button_ + 5 ? 166 : i >= 16 ? 116 : 80);
        int w = pl ? slot : ui_px(compact ? 34 : wide ? 138 : i >= 16 ? 94 : 62);
        if (reserved + slot > width() - pad && x > pad) { reserved = x = pad; y += row + pad; }
        controls_[i]->set_bounds({x, y, w, row});
        x += w + pad;
        reserved += slot + pad;
    }
    int toolbar_height = y + row + ui_px(30);
    toolbar_rect_ = {0, 0, width(), toolbar_height};
    if (confirm_) confirm_->arrange({0, 0, width(), height()});
}

void ImageViewerWindow::paint_comparison(Painter &painter) {
    auto &pair = *comparison_;
    const auto *job = pair.ready.get();
    auto &theme = current_theme();
    Message primary = pair.launched_pair ? "A: " + filename_only(current_file_) : tr("A: Edited");
    Message caption = !job ? tr("Loading comparison…") : job->composite ? primary + "   |   B: " + pair.label :
                          pair.show_reference ? "B: " + pair.label : primary;
    if (job && job->composite) {
        auto layout = *job->composite;
        if (layout.mode == PngComparison::Wipe) caption += tr(" · Drag split: ") + std::to_string(layout.divider(100)) + "%";
        if (layout.mode == PngComparison::Difference) caption += tr(" · RGB + alpha difference");
    }
    if (job) caption += "   ·   " + std::to_string(int(job->view.zoom * 100 + 0.5f)) +
                        (job->view.fit ? tr("% of fit") : "%");
    caption += tr("   ·   Ctrl+C: copy pair   ·   Space: A/B   ·   S: beside   ·   Ctrl+S: PNG   ·   Esc: end");
    if (!pair.exports.empty()) {
        const auto &files = pair.exports[pair.position]->files;
        caption = std::to_string(pair.position + 1) + "/" + std::to_string(pair.exports.size()) + " · ";
        if (!job) caption += (pair.issue ? pair.issue : tr("Checking pair…")) + " · ";
        caption += tr("←/→: pair · Esc: report · ");
        auto label = [&](size_t side) {
            Message text = side ? "B PNG" : tr("A Original");
            if (job) {
                auto size = (side ? job->peer->document : job->document)->original.oriented_size();
                text += " " + std::to_string(size.width) + "×" + std::to_string(size.height);
            }
            return text + ": " + filename_only(files[side].path);
        };
        if (!job || job->beside || job->composite) caption += label(0) + " | " + label(1);
        else caption += label(pair.show_reference);
    }
    if (pair.rebase && job) {
        auto dimensions = [](PngSize s) { return std::to_string(s.width) + "×" + std::to_string(s.height); };
        Message a = pair.raw_reference ? tr("A: New original") : tr("A: Old view");
        caption = (job->beside ? a + tr(" | B: New + edits") : pair.show_reference ? tr("B: New + edits") : a) +
                  tr(" · Source ") + dimensions(pair.rebase->reference) + " → " + dimensions(pair.reference->original.oriented_size()) +
                  tr(" · Space: A/B · Enter: apply · Esc: cancel");
    }
    if (pair.exports.empty() && !notice_.empty()) caption = notice_.text + " · " + caption;
    if (pair.exports.empty() && !status_.empty()) caption = status_ + " · " + caption;
    if (exporting_) caption = exporting_->clipboard ? tr("Copying comparison · Esc: cancel") :
                              pair.rebase ? tr("Saving old PNG · Esc: cancel") : tr("Exporting comparison · Esc: cancel");
    if (pair.changed) caption = pair.rebase ? tr("Preview expired · Esc to cancel, then review the latest version") :
                                             tr("Reference changed; showing snapshot   ·   ") + caption;
    if (pair.source_changed) caption = tr("Source changed on disk   ·   ") + caption;
    painter.draw_text({ui_px(10), toolbar_rect_.bottom() - ui_px(25), width() - ui_px(20), ui_px(22)},
                      caption.render(), theme.caption_font(), pair.issue || pair.changed || pair.source_changed ? theme.danger() : theme.text_secondary());
    if (!job && !pair.exports.empty()) return;
    painter.push_clip(canvas_rect_);
    auto draw = [&](const Worker::Job &pane, int left) {
        if (!pair.exports.empty() && !job->composite && pair.layout.background != PngSheet::Transparent)
            painter.fill_rect({left, canvas_rect_.y, pane.canvas.width, pane.canvas.height},
                              pair.layout.background == PngSheet::White ? Color(255, 255, 255) : Color(0, 0, 0));
        if (pane.surface.pixman_image())
            painter.draw_bitmap({left + pane.offset.x, canvas_rect_.y + pane.offset.y}, pane.surface);
    };
    if (!job || (pair.rebase && pair.changed)) {
        if (rendered_surface_.pixman_image())
            painter.draw_bitmap({canvas_rect_.x + rendered_offset_.x, canvas_rect_.y + rendered_offset_.y}, rendered_surface_);
    } else if (job->beside) {
        draw(*job, canvas_rect_.x);
        draw(*job->peer, canvas_rect_.x + job->canvas.width);
        painter.fill_rect({canvas_rect_.x + job->canvas.width, canvas_rect_.y, 1, canvas_rect_.height}, theme.surface_border());
    } else if (job->composite) {
        draw(*job, canvas_rect_.x);
        if (job->composite->mode == PngComparison::Wipe) {
            auto &bounds = job->bounds;
            int middle = canvas_rect_.x + bounds.x + job->composite->divider(bounds.width);
            painter.fill_rect({middle, canvas_rect_.y + bounds.y, 2, bounds.height}, theme.accent());
        }
    } else draw(pair.show_reference ? *job->peer : *job, canvas_rect_.x);
    if (pair.rebase && !pair.changed && job && (job->beside || pair.show_reference) &&
        job->peer->surface.pixman_image()) pair.reviewed = true;
    painter.pop_clip();
}

void ImageViewerWindow::on_paint(Painter &painter) {
    auto &theme = current_theme();
    painter.fill_rect(toolbar_rect_, theme.surface());
    painter.fill_rect({0, toolbar_rect_.bottom() - 1, width(), 1}, theme.surface_border());
    painter.fill_rect(canvas_rect_, theme.background());
    paint_strip(painter);
    if (comparison_) return paint_comparison(painter);

    Message caption = receiving_files_ ? tr("Receiving clipboard files…") : pasting_ ? tr("Receiving PNG…") : loading_ ? (loading_->clipboard_owner ? tr("Decoding PNG…") :
                                     loading_->importing ? tr("Checking image list… Esc to cancel") :
                                     loading_->inspection ? tr("Checking saved collection…") :
                                     loading_->mode != OpenMode::Exact ? tr("Loading images…") :
                                     tr("Loading ") + filename_only(loading_->path)) :
                                     !profile_error_.empty() ? profile_error_ : status_;
    const auto *preview = worker_ ? worker_->preview.get() : nullptr;
    if (cropping_) {
        caption = selecting_ ? tr("Crop: ") + std::to_string(selection_.size.width) + " × " +
                  std::to_string(selection_.size.height) + tr(" px   ·   Release to preview   ·   Esc to cancel") :
                  tr("Crop: drag on the image to select a region   ·   Esc to cancel");
    } else if (preview) {
        const auto size = preview->view.frame().region().size;
        caption = tr("Preview: ") + std::to_string(size.width) + " × " + std::to_string(size.height) + " px";
    } else if (transforming()) caption = tr("Transforming image… (Esc to cancel)");
    if (caption.empty() && exporting_) caption = exporting_->cancelled ? tr("Cancelling…") :
        exporting_->retry ? tr("Checking PNG and synchronizing folder…") :
        exporting_->sheet && exporting_->clipboard ? tr("Copying sheet page… (Esc to cancel)") :
        exporting_->sheet ? tr("Saving contact sheet… (Esc to cancel)") :
        exporting_->wallpaper ? tr("Preparing wallpaper… (Esc to cancel)") :
        exporting_->clipboard ? tr("Copying PNG… (Esc to cancel)") : tr("Saving PNG copy… (Esc to cancel)");
    if (caption.empty()) caption = recovery_error_;
    if (caption.empty() && checking_png_) caption = tr("Checking PNG recovery…");
    if (caption.empty() && png_count_ && notice_.empty()) caption = tr("PNG log · replacement history and export recovery");
    if (caption.empty() && project_) caption = tr("Processing project… Esc to cancel");
    if (caption.empty() && profile_busy_) caption = tr("Processing saved collection…");
    if (caption.empty()) caption = defaults_error_;
    if (caption.empty()) caption = notice_.text;
    if (caption.empty() && !problems_.empty()) {
        caption = std::to_string(problems_.size()) + tr(" changed or unavailable · F5 to review · ") +
                  filename_only(image_path(*problems_.begin()));
    }
    if (caption.empty() && current_) {
        const auto size = painted_.frame().region().size;
        caption = current_label() + "   ·   " +
                  (painted_.frame().cropped(current_->original.oriented_size()) ? tr("Crop: ") : "") +
                  std::to_string(size.width) + " × " + std::to_string(size.height) + tr(" px   ·   Zoom ") +
                  std::to_string(static_cast<int>(painted_.zoom * 100)) + "%";
    }
    if (playback_ != Playback::Stopped) {
        if (!skipped_slides_.empty()) caption = skipped_slides_ + " · " + caption;
        caption = (playback_ == Playback::Paused ? tr("Paused") : tr("Slideshow")) +
                  tr(" · F6 pause/resume · Esc stop · ") + caption;
    }
    if (current_ && current_->collection)
        caption = std::to_string(current_->position + 1) + "/" + std::to_string(current_->collection->size()) +
                  "   ·   " + caption;
    painter.draw_text({ui_px(10), toolbar_rect_.bottom() - ui_px(25), width() - ui_px(20), ui_px(22)},
                      caption.render(), theme.caption_font(), status_.empty() && recovery_error_.empty() && profile_error_.empty() ?
                      theme.text_secondary() : theme.danger());
    if (!current_) {
        painter.draw_text(canvas_rect_, (loading_ ? tr("Loading…") : tr("Open, drop or paste an image (Ctrl+V)")).render(), theme.default_font(),
                          theme.text_secondary(), TextAlignment::Center);
        return;
    }
    const auto &surface = preview ? preview->surface : rendered_surface_;
    const auto offset = preview ? preview->offset : rendered_offset_;
    if (!surface.pixman_image()) return;
    painter.push_clip(canvas_rect_);
    int x = canvas_rect_.x + offset.x;
    int y = canvas_rect_.y + offset.y;
    painter.draw_bitmap({x, y}, surface);
    // Application timeouts use steady_clock. Only the first paint of a
    // committed slide starts its dwell time; repaints never extend it.
    if (awaiting_paint_ && !loading_ && canvas_rect_.height > 0 && canvas_rect_.width > 0) {
        awaiting_paint_ = false;
        slide_timer_ = Application::instance()->set_timeout(slide_seconds_ * 1000, [this] {
            slide_timer_ = 0;
            step_slide(playback_forward_, false);
        });
    }
    painter.draw_rect({x - 1, y - 1, surface.width() + 2, surface.height() + 2}, theme.surface_border());
    if (selecting_) {
        const auto region = painted_.frame().region();
        const auto &b = rendered_bounds_;
        auto edge = [](int pixel, int span, int count) { return int((int64_t(pixel) * span + count - 1) / count); };
        const int sx = selection_.x - region.x, sy = selection_.y - region.y;
        const int left = canvas_rect_.x + b.x + edge(sx, b.width, region.size.width);
        const int top = canvas_rect_.y + b.y + edge(sy, b.height, region.size.height);
        const int right = canvas_rect_.x + b.x + edge(sx + selection_.size.width, b.width, region.size.width);
        const int bottom = canvas_rect_.y + b.y + edge(sy + selection_.size.height, b.height, region.size.height);
        const Color shade(0, 0, 0, 140);
        if (top > y) painter.fill_rect({x, y, surface.width(), top - y}, shade);
        if (bottom < y + surface.height()) painter.fill_rect({x, bottom, surface.width(), y + surface.height() - bottom}, shade);
        if (left > x) painter.fill_rect({x, top, left - x, bottom - top}, shade);
        if (right < x + surface.width()) painter.fill_rect({right, top, x + surface.width() - right, bottom - top}, shade);
        painter.draw_rect({left, top, right - left, bottom - top}, theme.accent());
    }
    painter.pop_clip();
}

void ImageViewerWindow::on_mouse_wheel(MouseEvent &event) {
    if (selecting_) return;
    if (comparison_ && !canvas_rect_.contains(event.pos())) return;
    if (!strip_.empty() && strip_rect_.contains(event.pos())) {
        if (event.wheel() > 0 && first_tile_ + strip_.size() < image_count()) ++first_tile_;
        else if (event.wheel() < 0 && first_tile_) --first_tile_;
        else return;
        layout_strip(false);
        return;
    }
    if (!canvas_rect_.contains(event.pos())) return;
    if (event.wheel() < 0) zoom_in();
    else zoom_out();
}

void ImageViewerWindow::on_mouse_down(MouseEvent &event) {
    if (comparison_) {
        auto &pair = *comparison_;
        if (!pair.ready || event.button() != MouseButton::Left || !canvas_rect_.contains(event.pos())) return;
        const auto &job = *pair.ready;
        if (pair.layout.mode == PngComparison::Wipe && !exporting_) {
            pair.moving_divider = true;
            return move_divider(event.pos().x);
        }
        bool right = job.beside ? event.pos().x >= canvas_rect_.x + job.canvas.width : !job.composite && pair.show_reference;
        auto bounds = right ? job.peer->bounds : job.bounds;
        pair.drag_width = bounds.width;
        pair.drag_height = bounds.height;
        drag_start_mouse_ = event.pos();
        drag_start_pan_x_ = pair.x;
        drag_start_pan_y_ = pair.y;
        is_dragging_ = true;
        return;
    }
    if (event.button() == MouseButton::Left && !strip_.empty() && strip_rect_.contains(event.pos())) {
        size_t slot = event.pos().x / tile_width_;
        if (slot < strip_.size()) select_tile(first_tile_ + slot);
        return;
    }
    if (event.button() == MouseButton::Left && canvas_rect_.contains(event.pos())) {
        if (cropping_) {
            crop_anchor_ = {event.pos().x - canvas_rect_.x, event.pos().y - canvas_rect_.y};
            if (!rendered_surface_.pixman_image() || !rendered_bounds_.contains(crop_anchor_)) return;
            selecting_ = true;
            update_crop(event.pos());
            return;
        }
        is_dragging_ = true;
        drag_start_mouse_ = event.pos();
        drag_start_pan_x_ = view_.pan_x;
        drag_start_pan_y_ = view_.pan_y;
    }
}

void ImageViewerWindow::on_mouse_up(MouseEvent &event) {
    if (comparison_) comparison_->moving_divider = false;
    if (selecting_ && event.button() == MouseButton::Left) {
        update_crop(event.pos());
        selecting_ = false;
        edit_orientation(Edit::Crop);
    }
    is_dragging_ = false;
}

void ImageViewerWindow::on_mouse_move(MouseEvent &event) {
    if (comparison_ && comparison_->moving_divider && !exporting_) return move_divider(event.pos().x);
    if (selecting_) { update_crop(event.pos()); return; }
    if (is_dragging_) {
        Point p = event.pos();
        if (comparison_) {
            auto &pair = *comparison_;
            pair.x = std::clamp(drag_start_pan_x_ + double(p.x - drag_start_mouse_.x) / pair.drag_width, -0.5, 0.5);
            pair.y = std::clamp(drag_start_pan_y_ + double(p.y - drag_start_mouse_.y) / pair.drag_height, -0.5, 0.5);
            request_render();
            return;
        }
        view_.local = true;
        view_.pan_x = drag_start_pan_x_ + (p.x - drag_start_mouse_.x);
        view_.pan_y = drag_start_pan_y_ + (p.y - drag_start_mouse_.y);
        request_render();
    }
}

void ImageViewerWindow::on_key_down(KeyEvent &event) {
    uint32_t sym = event.keysym();
    if (confirm_->is_visible() || relocating_) return;
    if (sym == XK_F2) { rename_sources(); return; }
    if (sym == XK_Escape && writing_list_) { writing_list_->cancel(); return; }
    if (sym == XK_Escape && project_) { cancel_project(); return; }
    if (comparison_) {
        switch (sym) {
        case XK_Left: case XK_Page_Up: step_export_pair(-1); break;
        case XK_Right: case XK_Page_Down: step_export_pair(1); break;
        case XK_Return: case XK_KP_Enter: confirm_rebase(true); break;
        case XK_Escape: if (exporting_) cancel_export(); else end_comparison(); break;
        case XK_space: switch_comparison(false); break;
        case XK_c: case XK_C: if (event.modifiers().ctrl) copy_image(); break;
        case XK_s: case XK_S: if (event.modifiers().ctrl) choose_export(); else switch_comparison(true); break;
        case XK_w: case XK_W: compose_comparison(PngComparison::Wipe); break;
        case XK_d: case XK_D: compose_comparison(PngComparison::Difference); break;
        case XK_plus: case XK_equal: case XK_KP_Add: zoom_in(); break;
        case XK_minus: case XK_KP_Subtract: zoom_out(); break;
        case XK_f: case XK_0: zoom_fit(); break;
        case XK_1: zoom_actual(); break;
        }
        return;
    }
    if (event.modifiers().ctrl && (sym == XK_l || sym == XK_L)) { browse_collections(); return; }
    if (sym == XK_Escape && playback_ != Playback::Stopped) { stop_slides(); return; }
    if (sym == XK_F6) { toggle_slides(); return; }
    if (sym == XK_Escape && resize_options_ && resize_options_->is_visible()) { resize_options_->close(); return; }
    if (sym == XK_Escape && pasting_) { cancel_paste(); return; }
    if (sym == XK_Escape && loading_) { cancel_open(); return; }
    if (sym == XK_Escape && exporting_) { cancel_export(); return; }
    if (sym == XK_Escape && transforming()) { cancel_transform(); return; }
    if (sym == XK_Escape && cropping_) { toggle_crop(); return; }
    if (selecting_) return;
    if (event.modifiers().ctrl && (sym == XK_z || sym == XK_Z)) {
        edit_orientation(event.modifiers().shift ? Edit::Redo : Edit::Undo);
        return;
    }
    if (event.modifiers().ctrl && (sym == XK_y || sym == XK_Y)) { edit_orientation(Edit::Redo); return; }
    if (event.modifiers().ctrl && (sym == XK_r || sym == XK_R)) { choose_resize(); return; }
    if (event.modifiers().ctrl && (sym == XK_c || sym == XK_C)) {
        if (event.modifiers().shift) choose_file_copy();
        else copy_image();
        return;
    }
    if (event.modifiers().ctrl && (sym == XK_v || sym == XK_V)) {
        if (loading_ || exporting_ || transforming() || (resize_options_ && resize_options_->is_visible())) return;
        cancel_paste();
        if (event.modifiers().alt) return paste_image(true);
        if (event.modifiers().shift) return paste_files();
        if (needs_resolution() || collection_dirty_) confirm_discard([this] { paste_image(); });
        else paste_image();
        return;
    }
    if (sym == XK_Delete) return remove_image();
    if (event.modifiers().ctrl && (sym == XK_s || sym == XK_S)) { if (!exporting_) choose_export(); return; }
    if (event.modifiers().ctrl && sym == XK_o) { choose_file(); return; }
    if (sym == XK_F5 && current_ && !current_->detached() && !loading_ && !pasting_ && !exporting_) {
        if (painted_.history.last && !current_->matches_path()) return review_change();
        if (current_->collection && !problems_.empty()) {
            stop_slides();
            confirm_->present(tr("Collection problems: ") + std::to_string(problems_.size()),
                image_path(*problems_.begin()) + tr("\nRepair moved paths or reload the displayed image."),
                tr("Repair tree"), [this] { choose_tree(); }, tr("Reload image"), [this] {
                    if (current_) start_open(current_file_, current_->collection, current_->position);
                });
            return;
        }
        start_open(current_file_, current_->collection ? current_->collection : current_->single_choice,
                   current_->position);
        return;
    }
    if (!strip_.empty()) {
        const size_t last = image_count() - 1;
        if (sym == XK_Home) { select_tile(0); return; }
        if (sym == XK_End) { select_tile(last); return; }
        if (sym == XK_Page_Up) { select_tile(active_tile_ > strip_.size() ? active_tile_ - strip_.size() : 0); return; }
        if (sym == XK_Page_Down) { select_tile(std::min(last, active_tile_ + strip_.size())); return; }
    }
    if (sym == XK_Left || sym == XK_BackSpace) {
        prev_image();
        return;
    }
    if (sym == XK_Right || sym == XK_space) {
        next_image();
        return;
    }
    if (sym == XK_plus || sym == XK_equal || sym == XK_KP_Add) {
        zoom_in();
        return;
    }
    if (sym == XK_minus || sym == XK_KP_Subtract) {
        zoom_out();
        return;
    }
    if (sym == XK_f || sym == XK_0) {
        zoom_fit();
        return;
    }
    if (sym == XK_1) {
        zoom_actual();
        return;
    }
    if (!event.modifiers().ctrl && !event.modifiers().alt) {
        switch (sym) {
        case XK_l: case XK_L: toggle_loop(); return;
        case XK_d: case XK_D: change_delay(); return;
        case XK_c: case XK_C: toggle_crop(); return;
        case XK_r: case XK_R: edit_orientation(event.modifiers().shift ? Edit::Left : Edit::Right); return;
        case XK_h: case XK_H: edit_orientation(Edit::Horizontal); return;
        case XK_v: case XK_V: edit_orientation(Edit::Vertical); return;
        case XK_2: edit_orientation(Edit::Reset); return;
        }
    }
    if (sym == XK_q || sym == XK_Q || sym == XK_Escape) {
        close();
        return;
    }
}

} // namespace SzpontView
