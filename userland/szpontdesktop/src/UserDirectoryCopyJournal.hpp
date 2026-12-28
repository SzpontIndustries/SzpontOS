#pragma once

// v3 adds a private container, a no-replace tree and an ordered manifest to
// the v2 profile transaction. A second atomic journal image seals the copy
// identities before the tree can leave the container.
struct CopyEntry {
    file_version_t source{}, target{};
    unsigned long mode{}, size{};
    // Bound by the current capacity pass only. Never trust a saved offset
    // across a restart; verify the private file again before extending it.
    file_version_t partial{};
};

struct CopyJournal {
    bool active{}, sealed{};
    string box;
    file_version_t container{};
    std::map<string, CopyEntry> entries;

    string work() const { return box + "/tree"; }

    void append(string &text) const {
        auto number = [&](unsigned long n) { text += std::to_string(n) + '\n'; };
        auto token = [&](file_version_t id) {
            number(id.filesystem); number(id.inode); number(id.generation); number(id.changes);
        };
        text += box + '\n';
        token(container);
        number(sealed);
        number(entries.size());
        // Length framing also supports tabs and newlines in document names.
        for (const auto &[path, e] : entries) {
            number(path.size());
            text += path;
            number(e.mode); number(e.size);
            token(e.source); token(e.target);
        }
    }

    bool decode(const string &text, size_t &pos, const string &from, const string &to,
                file_version_t tree, file_version_t parent) {
        auto end = text.find('\n', pos);
        if (end == string::npos) return false;
        box = text.substr(pos, end - pos);
        pos = end + 1;
        auto prefix = (parent_of(to) == "/" ? string{} : parent_of(to)) + "/.xdg-";
        if (!absolute(box) || parent_of(box) != parent_of(to) || box == to ||
            box.size() != prefix.size() + 6 || box.compare(0, prefix.size(), prefix)) return false;
        auto number = [&](unsigned long &out) {
            auto stop = text.find('\n', pos);
            if (stop == string::npos || stop == pos || stop - pos > 20) return false;
            auto value = text.substr(pos, stop - pos);
            errno = 0;
            out = strtoul(value.c_str(), nullptr, 10);
            pos = stop + 1;
            return !errno && std::to_string(out) == value;
        };
        auto token = [&](file_version_t &id) {
            return number(id.filesystem) && number(id.inode) && number(id.generation) && number(id.changes);
        };
        unsigned long flag, count;
        if (!token(container) || container.filesystem != parent.filesystem || !number(flag) || flag > 1 ||
            !number(count) || !count) return false;
        sealed = flag;
        while (count--) {
            unsigned long length;
            if (!number(length) || length > text.size() - pos || length + from.size() >= 256 ||
                length + to.size() >= 256 || length + work().size() >= 256) return false;
            string path = text.substr(pos, length);
            pos += length;
            if (!path.empty()) {
                auto slash = path.rfind('/');
                if (path.front() != '/' || path.back() == '/' || path.find("//") != string::npos ||
                    path.substr(slash + 1) == "." || path.substr(slash + 1) == "..") return false;
                auto p = entries.find(path.substr(0, slash));
                if (p == entries.end() || !S_ISDIR(p->second.mode)) return false;
            }
            CopyEntry e;
            if (!number(e.mode) || !number(e.size) || !token(e.source) || !token(e.target) ||
                e.source.filesystem != tree.filesystem || e.mode > 0177777 || e.size > 0x7fffffffffffffffUL ||
                (S_ISDIR(e.mode) && e.size) || (S_ISLNK(e.mode) && (!e.size || e.size >= 256)) ||
                !(S_ISDIR(e.mode) || S_ISREG(e.mode) || S_ISLNK(e.mode)) ||
                ((sealed || path.empty()) ? e.target.filesystem != parent.filesystem : e.target.filesystem != 0) ||
                !entries.emplace(path, e).second) return false;
        }
        return entries.count("") && S_ISDIR(entries.at("").mode) && same(entries.at("").source, tree);
    }
};
