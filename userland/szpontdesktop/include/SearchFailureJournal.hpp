#pragma once

#include "Config.hpp"
#include "PinnedDocuments.hpp"
#include "XdgApp.hpp"
#include <atomic>
#include <climits>

namespace SzpontDesktop {

// Worker-owned snapshot. A successful exec consumes the row; only the one
// handoff between durable checkpoints can be ambiguous after a crash.
class SearchFailureJournal {
public:
    enum class State { Pending, Unknown, Stale, NoHandler, Incompatible, Failed };
    struct Entry {
        DocumentLaunch::File file;
        State state{State::Pending};
        std::string mime, app;
    };
    using List = std::vector<Entry>;
    using Save = SzpontUI::ProfileSave;
    enum class Action { Load, Open, Retry, Move, Remove, Clear, Record };
    List entries;
    bool damaged{};
    bool invalid_move{}, full{};

    bool current_account() const {
        const char *system = getenv("SZPONT_SYSTEM_ONLY");
        return uid_ == geteuid() && uid_ == getuid() && temporary_ == (system && std::string_view(system) == "1") &&
               directory_ == SzpontUI::ProfileIO::profile_directory();
    }

    Save run(Action action, size_t index, List incoming, const std::string &path,
             const file_version_t &scope, const std::atomic<bool> &stop) {
        invalid_move = full = false;
        if (!attached()) return Save::Failed;
        if (action == Action::Load || action == Action::Open || action == Action::Record) {
            auto result = temporary_ ? Save::Saved : refresh();
            if (result != Save::Saved || action == Action::Load) return result;
            if (damaged) return Save::Failed;
            index = entries.size();
            if (index + incoming.size() > limit) { full = true; return Save::Failed; }
            if (action == Action::Open && !path.empty()) {
                file_version_t now{};
                if (szpont_lversion(path.c_str(), &now) || !DocumentLaunch::same_object(scope, now))
                    for (auto &entry : incoming) entry.state = State::Stale;
            }
            auto next = entries;
            for (auto &entry : incoming) next.push_back(std::move(entry));
            // Checkpoint the entire selection before probing even the first file.
            result = publish(next);
            if (result != Save::Saved || action == Action::Record) return result;
        } else {
            if (action == Action::Clear) return publish({});
            if (index >= entries.size()) return Save::Conflict;
            auto next = entries;
            if (action == Action::Remove) {
                next.erase(next.begin() + index);
                return publish(next);
            }
            if (action == Action::Move) {
                auto target = PinnedDocuments::inspect(path);
                auto &file = next[index].file;
                if (!target || target->folder || !DocumentLaunch::same_object(file.version, target->file.version) ||
                    file.version.changes != target->file.version.changes) {
                    invalid_move = true;
                    return Save::Failed;
                }
                file.path = path;
                file.parent = target->file.parent;
                if (next[index].state == State::Stale) next[index].state = State::Pending;
                return publish(next);
            }
        }

        const auto terminal = DesktopConfig::load().terminal;
        while (index < entries.size() && !stop) {
            if (action == Action::Open && entries[index].state != State::Pending) { ++index; continue; }
            auto next = entries;
            auto &entry = next[index];
            XdgApp app;
            entry.state = resolve(entry, app);
            Save result;
            if (entry.state == State::Unknown) {
                result = publish(next);
                if (result != Save::Saved) return result;
                // Reacquire and check the intent revision before exec. A
                // concurrent clear/retry must not race the handoff or receipt.
                result = publish(next, [&] {
                    entry.state = resolve(entry, app);
                    if (entry.state != State::Unknown || stop || !attached()) return;
                    if (app.launch_documents({entry.file}, terminal, {}, XdgApp::LaunchMode::Detached) >= 0)
                        next.erase(next.begin() + index);
                    else if (errno != EIO) entry.state = errno == ECANCELED ? State::Stale : State::Failed;
                });
            } else result = publish(next);
            if (result != Save::Saved || action == Action::Retry) return result;
            if (index < entries.size() && entries[index].state != State::Pending) ++index;
        }
        return Save::Saved;
    }

private:
    static constexpr size_t limit = 512;
    uid_t uid_ = geteuid();
    bool temporary_ = getenv("SZPONT_SYSTEM_ONLY") && std::string_view(getenv("SZPONT_SYSTEM_ONLY")) == "1";
    std::string directory_ = SzpontUI::ProfileIO::profile_directory();
    std::string name_ = "launcher-unopened-" + std::to_string(uid_);
    unsigned long revision_{}, digest_{};

    bool attached() const {
        if (temporary_) return current_account();
        const char *home = getenv("HOME");
        if (!current_account() || !home || *home != '/' || directory_.find(std::string(home) + '/') != 0 ||
            (directory_ + '/').find("/../") != directory_.npos) return false;
        size_t start = std::string_view(home).size();
        for (size_t end = start;; end = directory_.find('/', end + 1)) {
            struct stat st{};
            if (lstat(directory_.substr(0, end).c_str(), &st)) return end != start && errno == ENOENT;
            if (!S_ISDIR(st.st_mode) || st.st_uid != uid_) return false;
            if (end == directory_.npos) return true;
        }
    }

    static State resolve(Entry &entry, XdgApp &app) {
        XdgCli::Document doc("launcher");
        doc.approved = true;
        doc.operand = doc.path = entry.file.path;
        auto slash = doc.path.rfind('/');
        doc.parent = doc.path.substr(0, slash ? slash : 1);
        doc.version = entry.file.version;
        doc.directory = entry.file.parent;
        if (!doc.probe(doc.mime)) return State::Stale;
        if (doc.mime.empty()) return State::NoHandler;
        if (!entry.mime.empty() && entry.mime != doc.mime) return State::Incompatible;
        entry.mime = doc.mime;
        XdgRegistry::Version version;
        int error = 0;
        auto apps = XdgRegistry::scan_applications(entry.mime, version, error);
        if (error || apps.empty()) return State::NoHandler;
        auto choice = entry.app.empty() ? &apps.front() : XdgRegistry::find_by_id(apps, entry.app);
        if (!choice || (!entry.app.empty() && choice->id != entry.app) || !choice->document_batch_size() ||
            (entry.file.line && choice->position_format() == XdgApp::PositionFormat::Unsupported))
            return State::Incompatible;
        entry.app = choice->id;
        app = *choice;
        return doc.current() ? State::Unknown : State::Stale;
    }

    static unsigned long hash(std::string_view bytes) {
        return DocumentLaunch::checksum(14695981039346656037UL, bytes);
    }

    static std::string encode(const List &list, unsigned long revision) {
        std::string data = "unopened-v1\n";
        auto word = [&](unsigned long n) { DocumentLaunch::append_word(data, n); };
        word(geteuid()); word(revision); word(list.size());
        for (const auto &row : list) {
            word(static_cast<unsigned long>(row.state));
            for (auto v : {row.file.version, row.file.parent}) {
                word(v.filesystem); word(v.inode); word(v.generation); word(v.changes);
            }
            word(row.file.line); word(row.file.column);
            for (auto field : {&row.file.path, &row.mime, &row.app}) {
                word(field->size()); data += *field;
            }
        }
        word(hash(data));
        return data;
    }

    bool decode(std::string_view data) {
        constexpr std::string_view magic = "unopened-v1\n";
        if (data.substr(0, magic.size()) != magic || data.size() < magic.size() + 64) return false;
        auto expected = hash(data.substr(0, data.size() - 16));
        data.remove_prefix(magic.size());
        auto word = [&](unsigned long &n) {
            if (data.size() < 16) return false;
            auto end = data.data() + 16;
            auto [p, ec] = std::from_chars(data.data(), end, n, 16);
            data.remove_prefix(16);
            return ec == std::errc{} && p == end;
        };
        unsigned long uid, count, state, sum;
        if (!word(uid) || uid != uid_ || !word(revision_) || !revision_ || !word(count) || count > limit) return false;
        while (count--) {
            Entry row;
            if (!word(state) || state > static_cast<unsigned long>(State::Failed)) return false;
            row.state = static_cast<State>(state);
            auto &f = row.file;
            for (auto v : {&f.version, &f.parent})
                if (!word(v->filesystem) || !v->filesystem || !word(v->inode) || !word(v->generation) || !word(v->changes)) return false;
            if (!word(f.line) || !word(f.column) || !!f.line != !!f.column || f.line > LONG_MAX || f.column > LONG_MAX) return false;
            for (auto field : {&f.path, &row.mime, &row.app}) {
                unsigned long size;
                if (!word(size) || size > 255 || size > data.size()) return false;
                *field = data.substr(0, size);
                data.remove_prefix(size);
                if (!SzpontUI::Utf8::valid(*field) || std::any_of(field->begin(), field->end(),
                        [](unsigned char c) { return c < 32 || c == 127; })) return false;
            }
            if (f.path.empty() || f.path.front() != '/' || f.path.back() == '/' || f.path.find("//") != f.path.npos ||
                (f.path + '/').find("/../") != f.path.npos || (f.path + '/').find("/./") != f.path.npos ||
                (!row.app.empty() && !XdgRegistry::valid_id(row.app))) return false;
            entries.push_back(std::move(row));
        }
        return word(sum) && sum == expected && data.empty();
    }

    static bool load(int fd, SearchFailureJournal &out) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || st.st_size < 0 || st.st_size > 524288) return false;
        std::string data(st.st_size, '\0');
        for (size_t i = 0; i < data.size();) {
            auto n = read(fd, data.data() + i, data.size() - i);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            i += n;
        }
        out.digest_ = hash(data);
        out.damaged = !out.decode(data);
        if (out.damaged) { out.entries.clear(); out.revision_ = 0; }
        return true;
    }

    Save refresh() {
        using namespace SzpontUI;
        ProfileRead status;
        auto latest = ProfileIO::read_profile<SearchFailureJournal>(name_, {}, load, &status);
        if (status != ProfileRead::Loaded && status != ProfileRead::Missing) return Save::Failed;
        *this = std::move(latest);
        return Save::Saved;
    }

    Save publish(const List &next, const std::function<void()> &handoff = {}) {
        if (!attached()) return Save::Failed;
        if (temporary_) {
            if (handoff) handoff();
            entries = next;
            return Save::Saved;
        }
        std::string error, data;
        auto result = SzpontUI::ProfileIO::update_profile(name_, *this, load, [&](const auto &current) {
            if (current.revision_ != revision_ || current.digest_ != digest_) return Save::Conflict;
            if (!attached()) return Save::Failed;
            if (handoff) handoff();
            data = encode(next, revision_ + 1);
            SearchFailureJournal check;
            return check.decode(data) ? Save::Saved : Save::Failed;
        }, [&](FILE *out) { return fwrite(data.data(), 1, data.size(), out) == data.size(); }, error);
        if (result == Save::Conflict || result == Save::Indeterminate) refresh();
        return result;
    }
};

} // namespace SzpontDesktop
