#pragma once

constexpr int copyRead = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
constexpr int copyDir = copyRead | O_DIRECTORY;

bool identity(const string &path, file_version_t expected, bool exact = true) {
    file_version_t live{};
    if (szpont_lversion(path.c_str(), &live)) return problem(path, errno);
    return same(live, expected, exact) || problem(path + " changed", EAGAIN);
}

bool durable(int fd, const string &path) {
    int rc = sync_fd(fd);
    return !rc || problem(path, rc);
}

using Inventory = std::map<string, CopyEntry>;
bool link_text(const string &path, string &text);

// Insert children after their parent in lexical order. Keep just one directory
// descriptor open, even for a deeply nested tree.
bool inventory(const string &base, unsigned long volume, Inventory &items, bool source) {
    items.emplace("", CopyEntry{});
    size_t budget = 0;
    for (auto &[suffix, item] : items) {
        auto path = base + suffix;
        struct stat st{};
        if (path.size() >= 256) return problem(path, ENAMETOOLONG);
        if (lstat(path.c_str(), &st)) return problem(path, errno);
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) return problem(path, ENOTSUP);
        if (suffix.empty() && !S_ISDIR(st.st_mode)) return problem(path, ENOTDIR);
        if (szpont_lversion(path.c_str(), &item.source)) return problem(path, errno);
        if (item.source.filesystem != volume) return problem(path, EXDEV);
        if (st.st_uid != geteuid() || (!S_ISLNK(st.st_mode) && (st.st_mode & (S_ISUID | S_ISGID))))
            return problem(path, EPERM);
        item.mode = st.st_mode;
        item.size = S_ISDIR(st.st_mode) ? 0 : st.st_size;
        if (S_ISLNK(item.mode)) {
            string target;
            if (!link_text(path, target)) return false;
            item.size = target.size();
        } else if (source && st.st_gid != getegid() && ((item.mode >> 3) & 7) != (item.mode & 7)) {
            return problem(path + " group permissions cannot be preserved", EPERM);
        }
        if (!S_ISLNK(st.st_mode) && access(path.c_str(), R_OK | (S_ISDIR(st.st_mode) ? X_OK : 0)))
            return problem(path, errno);
        if (!S_ISDIR(item.mode)) continue;
        if (source && access(path.c_str(), W_OK)) return problem(path, errno);
        Descriptor fd{open(path.c_str(), copyDir)};
        file_version_t opened{};
        if (fd.fd < 0 || fversion(fd.fd, &opened)) return problem(path, errno);
        if (!same(opened, item.source)) return problem(path, EAGAIN);
        DIR *stream = fdopendir(fd.fd);
        if (!stream) return problem(path, errno);
        fd.fd = -1;
        int error = 0;
        for (;;) {
            errno = 0;
            auto entry = readdir(stream);
            if (!entry) { error = errno; break; }
            string name = entry->d_name;
            if (name == "." || name == "..") continue;
            auto child = suffix + '/' + name;
            budget += child.size() + 96;
            if (budget > journalLimit) { error = EFBIG; break; }
            if (name.empty() || name.find('/') != string::npos || !items.emplace(child, CopyEntry{}).second) {
                error = EIO; break;
            }
        }
        if (closedir(stream) && !error) error = errno;
        if (error) return problem(path, error);
        if (!identity(path, item.source)) return false;
    }
    return true;
}

bool capacity(const Migration &m, int fd, bool preview) {
    struct statvfs fs{};
    if (fstatvfs(fd, &fs)) return problem(m.to, errno);
    auto unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
    if (!unit) return problem(m.to, EIO);
    unsigned long blocks = 2, inodes = 1; // container and parent directory growth
    std::map<unsigned long, bool> seen;
    std::map<string, unsigned long> directoryBytes;
    for (const auto &[suffix, e] : m.copy.entries) {
        if (m.copy.work().size() + suffix.size() >= 256 || m.to.size() + suffix.size() >= 256)
            return problem(m.to + suffix, ENAMETOOLONG);
        if (!suffix.empty()) {
            auto slash = suffix.rfind('/');
            auto length = suffix.size() - slash - 1;
            if (fs.f_namemax && length > fs.f_namemax) return problem(m.to + suffix, ENAMETOOLONG);
            auto &used = directoryBytes[suffix.substr(0, slash)];
            auto record = (length + 11) & ~3UL;
            if (used + record > unit) { ++blocks; used = 0; }
            used += record;
        }
        if (S_ISDIR(e.mode)) directoryBytes[suffix] = 24; // . and ..
        if (!seen.emplace(e.source.inode, true).second) continue;
        ++inodes;
        auto data = S_ISDIR(e.mode) ? 1UL : e.size / unit + (e.size % unit != 0);
        // Ext2 stores twelve direct blocks, then blocks of 32-bit pointers.
        if (data > 12 && unit >= 512) {
            auto pointers = unit / 4;
            auto indirect = (data - 13) / pointers + 1;
            data += indirect;
            if (indirect > 1) data += (indirect - 2) / pointers + 1;
        }
        if (data > ~0UL - blocks) return problem(m.to, EOVERFLOW);
        blocks += data;
    }
    if (preview && printf("%zu entries; blocks (%lu bytes): %lu required, %lu available; inodes: %lu required, %lu available\n",
                          m.copy.entries.size(), unit, blocks, (unsigned long)fs.f_bavail,
                          inodes, (unsigned long)fs.f_favail) < 0) return false;
    if (fs.f_flag & ST_RDONLY) return problem(m.to, EROFS);
    return (blocks <= fs.f_bavail && inodes <= fs.f_favail) || problem(m.to, ENOSPC);
}

bool link_text(const string &path, string &text) {
    char bytes[256];
    auto n = readlink(path.c_str(), bytes, sizeof(bytes));
    if (n < 0) return problem(path, errno);
    if (!n || size_t(n) == sizeof(bytes)) return problem(path, ENAMETOOLONG);
    text.assign(bytes, n);
    return true;
}

// A partial regular file is an append-only checkpoint. Verify the entire
// prefix first; never truncate, replace, or append through a second name.
bool regular(const string &from, const string &to, const CopyEntry &e, bool fill, bool exists) {
    Descriptor in{open(from.c_str(), copyRead)};
    file_version_t id{};
    if (in.fd < 0 || fversion(in.fd, &id)) return problem(from, errno);
    if (!same(id, e.source)) return problem(from, EAGAIN);
    int flags = copyRead;
    if (!exists) flags = O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW;
    Descriptor out{open(to.c_str(), flags, 0600)};
    struct stat st{};
    file_version_t start{};
    if (out.fd < 0 || fstat(out.fd, &st) || fversion(out.fd, &start)) return problem(to, errno);
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (unsigned long)st.st_size > e.size ||
        (!fill && (unsigned long)st.st_size != e.size)) return problem(to, EAGAIN);
    auto prefix = (unsigned long)st.st_size;
    auto readAll = [](int fd, char *p, size_t len) {
        while (len) {
            auto n = read(fd, p, len);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n ? errno : EIO;
            p += n; len -= n;
        }
        return 0;
    };
    char a[16384], b[16384];
    for (unsigned long pos = 0; pos < e.size;) {
        auto end = pos < prefix ? prefix : e.size;
        size_t count = end - pos > sizeof(a) ? sizeof(a) : end - pos;
        if (int rc = readAll(in.fd, a, count)) return problem(from, rc);
        if (pos < prefix) {
            if (int rc = readAll(out.fd, b, count)) return problem(to, rc);
            if (memcmp(a, b, count)) return problem(to + " content mismatch", EAGAIN);
        } else {
            if (pos == prefix && exists) {
                if (st.st_nlink != 1 || (st.st_mode & 0777) != 0600) return problem(to, EPERM);
                close(out.fd);
                out.fd = open(to.c_str(), O_WRONLY | O_APPEND | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
                file_version_t live{};
                if (out.fd < 0 || fversion(out.fd, &live)) return problem(to, errno);
                if (!same(start, live)) return problem(to, EAGAIN);
            }
            for (size_t offset = 0; offset < count;) {
                auto n = write(out.fd, a + offset, count - offset);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return problem(to, n ? errno : EIO);
                offset += n;
            }
        }
        pos += count;
    }
    if (fill && (st.st_mode & 07777) != (e.mode & 01777)) {
        if (st.st_nlink != 1 || (st.st_mode & 07777) != 0600) return problem(to, EPERM);
        if (fchmod(out.fd, e.mode & 01777)) return problem(to, errno);
    }
    if (fill && !durable(out.fd, to)) return false;
    int fd = out.fd;
    out.fd = -1;
    if (close(fd)) return problem(to, errno);
    return identity(from, e.source);
}

bool populate(Migration &m) {
    auto &c = m.copy;
    const auto base = c.work();
    std::map<unsigned long, string> first;
    for (const auto &[suffix, e] : c.entries) {
        auto from = m.from + suffix, to = base + suffix;
        if (!identity(from, e.source) || !identity(c.box, c.container, false) ||
            !identity(base, c.entries.at("").target, false)) return false;
        struct stat st{};
        bool exists = !lstat(to.c_str(), &st);
        if (!exists && errno != ENOENT) return problem(to, errno);
        if (exists && ((st.st_mode & S_IFMT) != (e.mode & S_IFMT) || st.st_uid != geteuid() ||
                       (st.st_mode & (S_ISUID | S_ISGID))))
            return problem(to, EAGAIN);
        file_version_t made{};
        if (S_ISDIR(e.mode)) {
            if (!exists && szpont_stage(to.c_str(), nullptr, &made)) return problem(to, errno);
            continue;
        }
        auto [it, unique] = first.emplace(e.source.inode, to);
        if (!unique) {
            if (!exists) {
                // link(2) follows the source on SzpontOS; linkat with zero flags does not.
                constexpr long linkAt = 265;
                auto rc = syscall(linkAt, AT_FDCWD, it->second.c_str(), AT_FDCWD, to.c_str(), 0);
                if (rc < 0) return problem(to, -rc);
            }
        } else if (S_ISLNK(e.mode)) {
            string value;
            if (!link_text(from, value)) return false;
            if (!exists && szpont_stage(to.c_str(), value.c_str(), &made)) return problem(to, errno);
        } else if (!regular(from, to, e, true, exists)) return false;
    }
    for (auto it = c.entries.rbegin(); it != c.entries.rend(); ++it) {
        const auto &e = it->second;
        if (!S_ISDIR(e.mode)) continue;
        auto path = base + it->first;
        Descriptor fd{open(path.c_str(), copyDir)};
        struct stat st{};
        if (fd.fd < 0 || fstat(fd.fd, &st)) return problem(path, errno);
        if ((st.st_mode & 07777) != (e.mode & 01777)) {
            if ((st.st_mode & 07777) != 0700) return problem(path, EPERM);
            if (fchmod(fd.fd, e.mode & 01777)) return problem(path, errno);
        }
        if (!durable(fd.fd, path)) return false;
    }
    return true;
}

bool seal_copy(Migration &m) {
    auto &c = m.copy;
    auto base = c.work();
    Inventory actual;
    if (!inventory(base, m.targetParent.filesystem, actual, false)) return false;
    if (actual.size() != c.entries.size()) return problem(base, EAGAIN);
    std::map<unsigned long, unsigned long> forward, reverse;
    for (auto &[suffix, e] : c.entries) {
        auto from = m.from + suffix, to = base + suffix;
        auto found = actual.find(suffix);
        if (found == actual.end() || e.mode != found->second.mode || e.size != found->second.size)
            return problem(to, EAGAIN);
        auto id = found->second.source;
        if (suffix.empty() && !same(id, e.target, false)) return problem(to, EAGAIN);
        e.target = id;
        if (forward.emplace(e.source.inode, id.inode).first->second != id.inode ||
            reverse.emplace(id.inode, e.source.inode).first->second != e.source.inode) return problem(to, EAGAIN);
        if (S_ISREG(e.mode) && !regular(from, to, e, false, true)) return false;
        if (S_ISLNK(e.mode)) {
            string a, b;
            if (!link_text(from, a) || !link_text(to, b)) return false;
            if (a != b) return problem(to, EAGAIN);
        }
    }
    c.sealed = true;
    return true;
}

// Moving the root across parents can update its '..' entry and hence its
// version. Rebind only that counter after checking the entire published
// namespace, including unexpected names directly under the new root.
bool published_tree(const Migration &m, file_version_t &root) {
    Inventory live;
    if (!inventory(m.to, m.targetParent.filesystem, live, false)) return false;
    if (live.size() != m.copy.entries.size()) return problem(m.to, EAGAIN);
    for (const auto &[suffix, e] : m.copy.entries) {
        auto it = live.find(suffix);
        if (it == live.end() || !same(it->second.source, e.target, !suffix.empty()) ||
            it->second.mode != e.mode || it->second.size != e.size) return problem(m.to + suffix, EAGAIN);
    }
    root = live.at("").source;
    return true;
}

bool missing(const string &path) {
    struct stat st{};
    if (!lstat(path.c_str(), &st)) return problem(path, EEXIST);
    return errno == ENOENT || problem(path, errno);
}

// Only remove a recorded name. Empty-directory removal is enforced by the
// filesystem; newly added children are never enumerated for deletion.
template<class Check>
bool discard_if(const string &path, file_version_t expected, Check check) {
    for (int retry = 0; retry < 6; ++retry) {
        auto epoch = szpont_tree_epoch();
        if (!check()) return false;
        file_version_t parent{};
        if (szpont_lversion(parent_of(path).c_str(), &parent)) return problem(path, errno);
        if (!szpont_publish_tree(path.c_str(), nullptr, &expected, &parent, epoch)) return true;
        if (errno != EAGAIN) return problem(path, errno);
    }
    return problem(path, EAGAIN);
}

bool discard(const string &path, file_version_t expected) {
    return discard_if(path, expected, [] { return true; });
}

// An unsealed checkpoint has no durable identities for individual copies.
// On rollback bind only verified prefixes; leave an ambiguous private tree
// for its owner rather than guessing which files are safe to delete.
bool bind_partial(Migration &m) {
    auto &c = m.copy;
    Inventory partial;
    if (!inventory(c.work(), m.targetParent.filesystem, partial, false)) return false;
    for (const auto &[suffix, item] : partial) {
        auto it = c.entries.find(suffix);
        if (it == c.entries.end()) return false;
        auto &e = it->second;
        if ((item.mode & S_IFMT) != (e.mode & S_IFMT) || item.size > e.size ||
            (item.mode != e.mode && item.mode != (S_IFDIR | 0700) && item.mode != (S_IFREG | 0600))) return false;
        if (suffix.empty() && !same(item.source, e.target, false)) return false;
        auto from = m.from + suffix, to = c.work() + suffix;
        if (S_ISREG(item.mode)) {
            auto prefix = e;
            prefix.size = item.size;
            if (!regular(from, to, prefix, false, true)) return false;
        } else if (S_ISLNK(item.mode)) {
            string a, b;
            if (!link_text(from, a) || !link_text(to, b) || a != b) return false;
        }
        e.target = item.source;
    }
    return true;
}

bool clean_tree(const Migration &m, bool rollback, const string &file, file_version_t profile) {
    const auto &c = m.copy;
    auto base = rollback ? c.work() : m.from;
    auto root = rollback ? c.entries.at("").target : m.tree;
    struct stat st{};
    if (lstat(base.c_str(), &st)) return errno == ENOENT || problem(base, errno);
    if (!identity(base, root, false)) return false;
    std::map<unsigned long, size_t> links;
    for (const auto &[suffix, e] : c.entries) ++links[e.source.inode];
    for (auto it = c.entries.rbegin(); it != c.entries.rend(); ++it) {
        auto path = base + it->first;
        auto e = it->second;
        if (lstat(path.c_str(), &st)) {
            if (errno == ENOENT) continue;
            return problem(path, errno);
        }
        file_version_t live{};
        if (szpont_lversion(path.c_str(), &live)) return problem(path, errno);
        auto expected = rollback ? e.target : e.source;
        if (!same(live, expected, false) || live.filesystem != root.filesystem ||
            (st.st_mode & S_IFMT) != (e.mode & S_IFMT) || st.st_uid != geteuid()) return problem(path, EAGAIN);
        // Removing one hard link advances the shared inode version. Require
        // identical bytes again before retiring another name, even on resume.
        if (!S_ISDIR(e.mode) && !same(live, expected)) {
            if (links[e.source.inode] < 2 || st.st_mode != e.mode) return problem(path, EAGAIN);
            auto from = m.from + it->first, to = (rollback ? base : m.to) + it->first;
            if (!rollback) e.source = live;
            if (S_ISREG(e.mode)) {
                if (!regular(from, to, e, false, true)) return false;
            } else {
                string a, b;
                if (!link_text(from, a) || !link_text(to, b) || a != b) return problem(path, EAGAIN);
            }
        }
        if (!discard_if(path, live, [&]() {
            if (!identity(file, profile) || !identity(base, root, false)) return false;
            if (rollback) return identity(c.box, c.container, false) && identity(m.from, m.tree, false);
            return identity(m.to, c.entries.at("").target, false) &&
                   identity(m.to + it->first, e.target, !it->first.empty());
        })) return false;
    }
    return true;
}

bool migrate_copy(Migration &m, const Request &request, Profile &profile, Profile &record,
                  const string &home, const string &config, const string &journal,
                  int root, int dir, int left, int right, bool committed) {
    auto &c = m.copy;
    const auto src = parent_of(m.from), dst = parent_of(m.to), file = config + "/user-dirs.dirs";
    auto anchors = [&]() {
        return identity(home, m.account, false) && identity(config, m.configDir, false) &&
               identity(src, m.sourceParent, false) && identity(dst, m.targetParent, false) &&
               identity(file, committed ? m.after : profile.version) &&
               (record.version.filesystem ? identity(journal, record.version) : missing(journal));
    };
    if (!anchors()) return false;
    if (request.move) {
        c.active = true;
        c.box = (dst == "/" ? "" : dst) + string("/.xdg-XXXXXX");
        if (int rc = directory(m.from, false)) return problem(m.from, rc);
        if (!missing(m.to) || !inventory(m.from, m.sourceParent.filesystem, c.entries, true)) return false;
        m.tree = c.entries.at("").source;
        if (!capacity(m, right, request.preview && !request.tsv)) return false;
        for (auto path : {&src, &dst, &home, &config})
            if (access(path->c_str(), W_OK)) return problem(*path, errno);
        if (request.preview) return m.report("preview", request.tsv);
    } else if (!committed) {
        Profile staged;
        if (!staged.load(m.tmp, home) || !same(staged.version, m.after) ||
            (!request.rollback && staged.data != profile.data)) return problem(m.tmp, EAGAIN);
    }

    bool published = committed;
    auto &tree = c.entries.at("").target;
    if (!request.move && !committed) {
        file_version_t live{};
        if (!szpont_lversion(m.to.c_str(), &live)) {
            published = same(live, tree, false);
            if (!published && !request.rollback) return problem(m.to, EEXIST);
        } else if (errno != ENOENT) return problem(m.to, errno);
    }
    if (published && !c.sealed) return problem(journal, EINVAL);
    file_version_t publishedRoot{};
    if (published && !committed && !published_tree(m, publishedRoot)) return false;
    auto validate = [&]() {
        if (!anchors()) return false;
        if (request.rollback && !identity(m.from, m.tree, false)) return false;
        if (published && !committed && !identity(m.to, publishedRoot)) return false;
        if (!committed && !identity(m.tmp, m.after)) return false;
        if (!committed && !request.rollback && !published && !missing(m.to)) return false;
        if (!committed && (!request.rollback || published) && !identity(c.box, c.container, false)) return false;
        for (const auto &[suffix, e] : c.entries) {
            if (!committed && !request.rollback && !identity(m.from + suffix, e.source)) return false;
            if (c.sealed && !committed && (!request.rollback || published) &&
                !identity((published ? m.to : c.work()) + suffix, e.target, !published || !suffix.empty())) return false;
        }
        return true;
    };
    auto guarded = [&](const string &path, auto op) {
        for (int n = 0; n < 6; ++n) {
            auto epoch = szpont_tree_epoch();
            if (!validate()) return false;
            if (epoch != szpont_tree_epoch()) continue;
            if (!op(epoch)) return true;
            if (errno != EAGAIN) return problem(path, errno);
        }
        return problem(path, EAGAIN);
    };
    auto checkpoint = [&]() {
        auto image = m.encode();
        if (image.size() > journalLimit) return problem(journal, EFBIG);
        string temp;
        file_version_t token{};
        if (!stage(home, image, temp, token)) return false;
        if (!guarded(journal, [&](unsigned long epoch) {
            file_version_t parent{};
            if (fversion(root, &parent)) return -1;
            return szpont_publish_sibling(temp.c_str(), journal.c_str(), &token,
                        record.version.filesystem ? &record.version : nullptr, &parent, epoch);
        })) {
            szpont_publish_file(temp.c_str(), nullptr, 0, &token, nullptr);
            return false;
        }
        record.version = token;
        return true;
    };

    Descriptor box{-1};
    if (request.move) {
        if (!stage(config, profile.data, m.tmp, m.after)) return false;
        c.box.replace(c.box.size() - 6, 6, m.tmp.substr(m.tmp.size() - 6));
        auto prepare = [&]() {
            if (c.box == m.to) return problem(c.box, EEXIST);
            if (szpont_stage(c.box.c_str(), nullptr, &c.container)) return problem(c.box, errno);
            box.fd = open(c.box.c_str(), copyDir);
            if (box.fd < 0 || szpont_stage(c.work().c_str(), nullptr, &tree)) return problem(c.box, errno);
            return durable(box.fd, c.box) && durable(right, dst) && durable(dir, config) && checkpoint();
        };
        if (!prepare()) {
            if (tree.filesystem) discard(c.work(), tree);
            file_version_t live{};
            if (c.container.filesystem && !szpont_lversion(c.box.c_str(), &live) && same(live, c.container, false))
                discard(c.box, live);
            szpont_publish_file(m.tmp.c_str(), nullptr, 0, &m.after, nullptr);
            return false;
        }
    } else if (!committed) {
        box.fd = open(c.box.c_str(), copyDir);
        if (box.fd < 0 && (!request.rollback || published || errno != ENOENT)) return problem(c.box, errno);
    }
    if (box.fd >= 0) {
        file_version_t id{};
        struct stat st{};
        if (fversion(box.fd, &id) || fstat(box.fd, &st)) return problem(c.box, errno);
        if (!same(id, c.container, false) || st.st_uid != geteuid() || (st.st_mode & 0077)) return problem(c.box, EPERM);
    }
    if (!validate()) return false;
    if (request.status) {
        if (published && !identity(m.to, tree, false)) return false;
        if (!published && !identity(c.work(), tree, false)) return false;
        return m.report(committed ? "committed" : published ? "moved" : "prepared", request.tsv);
    }
    if (!durable(root, home)) return false;
    if (!request.rollback && !c.sealed) {
        if (!populate(m) || !seal_copy(m) || !durable(box.fd, c.box) || !checkpoint() || !durable(root, home))
            return false;
    }
    if (!committed && (request.rollback ? published : !published)) {
        auto from = published ? m.to : c.work(), to = published ? c.work() : m.to;
        if (!guarded(to, [&](unsigned long epoch) {
            file_version_t live{}, parent{};
            if (szpont_lversion(from.c_str(), &live) || fversion(published ? box.fd : right, &parent)) return -1;
            return szpont_publish_tree(from.c_str(), to.c_str(), &live, &parent, epoch);
        })) return false;
        published = !published;
        if (published && !published_tree(m, publishedRoot)) return false;
    }
    if ((box.fd >= 0 && !durable(box.fd, c.box)) || !durable(right, dst)) return false;
    if (!committed && !request.rollback) {
        if (!guarded(file, [&](unsigned long epoch) {
            file_version_t parent{};
            if (fversion(dir, &parent)) return -1;
            return szpont_publish_sibling(m.tmp.c_str(), file.c_str(), &m.after, &m.before, &parent, epoch);
        })) return false;
        committed = true;
    }
    if (!durable(dir, config) || !anchors()) return false;
    if (committed && !identity(m.to, tree, false)) return false;
    bool keep = false;
    if (request.rollback && box.fd >= 0 && !c.sealed) {
        struct stat st{};
        if (!lstat(c.work().c_str(), &st)) keep = !bind_partial(m);
        else if (errno != ENOENT) return problem(c.work(), errno);
    }
    if (keep) fprintf(stderr, "xdg-user-dirs-update: retained unverified copy in %s\n", c.box.c_str());
    else if ((!request.rollback || box.fd >= 0) &&
             !clean_tree(m, request.rollback, file, committed ? m.after : profile.version)) return false;
    file_version_t live{};
    if (!keep) {
        if (!szpont_lversion(c.box.c_str(), &live)) {
            if (!same(live, c.container, false) || !discard(c.box, live)) return false;
        } else if (errno != ENOENT) return problem(c.box, errno);
    }
    if (!durable(left, src) || !durable(right, dst) || !guarded(journal, [&](unsigned long epoch) {
        file_version_t parent{};
        if (fversion(root, &parent)) return -1;
        return szpont_publish_sibling(journal.c_str(), nullptr, &record.version, nullptr, &parent, epoch);
    }) || !durable(root, home)) return false;
    if (request.rollback) {
        if (szpont_publish_file(m.tmp.c_str(), nullptr, 0, &m.after, nullptr)) return problem(m.tmp, errno);
        return durable(dir, config);
    }
    return true;
}
