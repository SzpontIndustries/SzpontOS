#pragma once

// Included alongside CollectedDocument. Keep the full approval, including
// symlink tokens and stat fallback, rather than just the public OpenFile view.
struct PickerCollections {
    using Documents = std::vector<CollectedDocument>;
    static constexpr size_t max_sets = 16;
    static constexpr size_t max_bytes = 1024 * 1024;
    uint64_t revision{};
    std::map<std::string, Documents> sets;

    static bool valid_text(const std::string &s, size_t limit) {
        return !s.empty() && s.size() <= limit && Utf8::valid(s) &&
            std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }

    // Version 1: little-endian 64-bit fields and length-prefixed strings.
    // Never persist struct padding, pointers or ABI-dependent field widths.
    struct Codec {
        std::string bytes;
        size_t pos{};
        bool reading{};

        bool number(uint64_t &n) {
            if (reading) {
                if (bytes.size() - pos < 8) return false;
                n = 0;
                for (unsigned i = 0; i < 8; ++i) n |= uint64_t((unsigned char)bytes[pos++]) << (8 * i);
            } else {
                for (unsigned i = 0; i < 8; ++i) bytes += char(n >> (8 * i));
            }
            return true;
        }

        bool text(std::string &s, size_t limit) {
            uint64_t length = s.size();
            if (!number(length) || length > limit) return false;
            if (reading) {
                if (length > bytes.size() - pos) return false;
                s.assign(bytes, pos, length);
                pos += length;
            } else bytes += s;
            return valid_text(s, limit);
        }

        bool version(file_version_t &v) {
            return number(v.filesystem) && number(v.inode) && number(v.generation) && number(v.changes);
        }

        bool identity(PickerIdentity &id, mode_t type) {
            if (!version(id.object) || !version(id.link)) return false;
            uint64_t size = id.size, mt = id.modified.tv_sec, mn = id.modified.tv_nsec;
            uint64_t ct = id.changed.tv_sec, cn = id.changed.tv_nsec;
            if (!number(size) || !number(mt) || !number(mn) || !number(ct) || !number(cn) ||
                mn >= 1000000000 || cn >= 1000000000) return false;
            id.type = type;
            id.size = size;
            id.modified = {time_t(mt), long(mn)};
            id.changed = {time_t(ct), long(cn)};
            return true;
        }

        bool process(PickerCollections &data) {
            constexpr uint64_t magic = 0x3153544553505a53ULL; // SZPSETS1
            uint64_t tag = magic, uid = geteuid(), count = data.sets.size();
            if (!number(tag) || tag != magic || !number(uid) || uid != geteuid() ||
                !number(data.revision) || !data.revision || !number(count) || count > max_sets) return false;
            auto it = data.sets.begin();
            for (size_t i = 0; i < count; ++i) {
                std::string name = reading ? std::string{} : it->first;
                if (!text(name, 64) || ProfileIO::trim(name) != name) return false;
                if (reading && !data.sets.try_emplace(name).second) return false;
                auto &docs = data.sets.at(name);
                uint64_t n = docs.size();
                if (!number(n) || !n || n > FilePicker::collection_limit) return false;
                docs.resize(n);
                std::set<std::string> seen;
                for (auto &doc : docs) {
                    if (!text(doc.path, 255) || doc.path.front() != '/' || doc.path.back() == '/' ||
                        !seen.insert(doc.path).second || !identity(doc.approved.file, S_IFREG) ||
                        !identity(doc.approved.parent, S_IFDIR)) return false;
                }
                if (!reading) ++it;
            }
            return reading ? pos == bytes.size() : bytes.size() <= max_bytes;
        }
    };

    static bool load(int fd, PickerCollections &data) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077) ||
            st.st_nlink != 1 || st.st_size <= 0 || size_t(st.st_size) > max_bytes) return false;
        Codec codec;
        codec.reading = true;
        codec.bytes.resize(st.st_size);
        for (size_t pos = 0; pos < codec.bytes.size();) {
            auto n = read(fd, codec.bytes.data() + pos, codec.bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return codec.process(data);
    }
};

struct CollectionEdit {
    enum Operation { Read, Create, Update, Delete } operation{Read};
    uint64_t expected{};
    std::string name;
    PickerCollections::Documents documents;
    PickerCollections result;
    ProfileSave state{ProfileSave::Failed};
    std::string error;

    void execute(const PickerViewProfile &profile) {
        if (!profile.attached()) return;
        auto key = "file-picker-sets-" + std::to_string(profile.account);
        if (operation == Read) {
            ProfileRead status;
            result = ProfileIO::read_profile<PickerCollections>(key, {}, PickerCollections::load, &status);
            if ((status == ProfileRead::Loaded || status == ProfileRead::Missing) && profile.attached())
                state = ProfileSave::Saved;
            return;
        }
        PickerCollections::Codec codec;
        state = ProfileIO::update_profile(key, result, PickerCollections::load, [&](PickerCollections &current) {
            if (current.revision != expected || expected == UINT64_MAX || !profile.attached())
                return ProfileSave::Conflict;
            auto &sets = current.sets;
            if (operation == Create && sets.count(name)) {
                error = "Name already used. Select the set to update it.";
                return ProfileSave::Failed;
            }
            if (operation != Create && !sets.count(name)) return ProfileSave::Conflict;
            if (operation == Delete) sets.erase(name);
            else sets[name] = std::move(documents);
            ++current.revision; // Keep the revision even after deleting the last set.
            if (!codec.process(current)) {
                error = sets.size() > PickerCollections::max_sets ? "Limit: 16 document sets." : "Invalid set name or document path.";
                return ProfileSave::Failed;
            }
            return ProfileSave::Saved;
        }, [&](FILE *out) {
            return fwrite(codec.bytes.data(), 1, codec.bytes.size(), out) == codec.bytes.size();
        }, error, [&](const std::string &, int) { return profile.attached(); });
    }
};
