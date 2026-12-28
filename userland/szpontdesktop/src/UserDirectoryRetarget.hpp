#pragma once

// An unsealed tree cannot have left its container: publication requires a
// durable seal first. A sealed copy on a lost volume is ambiguous, however.
bool unpublished(const RetiredCopy &old, bool sealed, bool &offline) {
    auto parent = parent_of(old.to);
    file_version_t live{};
    int rc = directory(parent, false);
    if (!rc && szpont_lversion(parent.c_str(), &live)) rc = errno;
    offline = rc == ENOENT || rc == ENODEV || rc == ENXIO || rc == EIO ||
              (!rc && live.filesystem != old.parent.filesystem);
    if (offline && !sealed) return true;
    if (rc) return problem(parent, rc);
    if (!same(live, old.parent, false)) return problem(parent + " replaced", EAGAIN);
    return missing(old.to) && identity(old.box, old.container, false) &&
           identity(old.box + "/tree", old.tree, sealed);
}

bool redirect_copy(Migration &m, const Request &request, Profile &profile, const string &home,
                   const string &config, const string &journal, RetiredCopy &old) {
    auto &c = m.copy;
    const auto &to = request.path;
    if (contains(m.from, to) || contains(to, m.from) || contains(to, home) || contains(to, config) ||
        contains(old.box, to) || contains(to, old.box) || contains(old.to, to) || contains(to, old.to) ||
        to == journal || to == old.tmp || c.retired.size() >= 128) return problem(to, EINVAL);
    for (const auto &[box, prior] : c.retired)
        if (contains(box, to) || contains(to, box) || to == prior.tmp) return problem(to, EINVAL);
    bool offline;
    if (!unpublished(old, c.sealed, offline) || !missing(to)) return false;
    if (offline && parent_of(to) == parent_of(old.to)) return problem(to + " on replaced mount", EAGAIN);
    if (!offline) {
        // Populate changes the private tree's counter. Freeze its current
        // version so a later replacement of a child prevents cleanup.
        file_version_t live{};
        if (szpont_lversion(c.work().c_str(), &live)) return problem(c.work(), errno);
        if (!same(live, old.tree, c.sealed)) return problem(c.work(), EAGAIN);
        old.tree = live;
    }
    Profile staged;
    if (!staged.load(old.tmp, home) || !same(staged.version, old.staged) || staged.data != profile.data)
        return problem(old.tmp, EAGAIN);
    if (int rc = directory(m.from, false)) return problem(m.from, rc);
    Inventory live;
    if (!inventory(m.from, m.tree.filesystem, live, true)) return false;
    if (live.size() != c.entries.size()) return problem(m.from + " changed", EAGAIN);
    for (const auto &[suffix, e] : live) {
        auto found = c.entries.find(suffix);
        if (found == c.entries.end() || !same(found->second.source, e.source) ||
            found->second.mode != e.mode || found->second.size != e.size)
            return problem(m.from + suffix + " changed", EAGAIN);
    }
    Settings paths;
    for (const auto &[key, suffix] : m.suffixes) {
        if (!absolute(to + suffix)) return problem(key, ENAMETOOLONG);
        paths.emplace(key, to + suffix);
    }
    if (!profile.assign(paths, home)) return false;
    if (!c.retired.emplace(old.box, old).second) return problem(old.box, EINVAL);
    c.entries.swap(live); // Only source identities survive the switch.
    c.container = {};
    c.sealed = false;
    m.tmp.clear();
    m.after = {};
    m.to = to;
    if (!request.preview) return true;
    if (!m.report("preview", request.tsv)) return false;
    return printf(request.tsv ? "source\tverified\t%s\nprevious\t%s\t%s\t%s\n" :
                  "Source verified: %s\nPrevious target: %s\nPrevious copy: %s (%s); restart from source\n",
                  m.from.c_str(), old.to.c_str(), old.box.c_str(),
                  offline ? "offline; retain unless verified" : "cleanup only after verification") >= 0;
}

// Best effort only: a missing disk must not prevent recovery. Rebind each
// prefix against the still-intact source, never against the new workspace.
bool retire_workspace(const Migration &m, const RetiredCopy &old, const string &file,
                      const string &journal, file_version_t record) {
    auto parent = parent_of(old.to);
    if (directory(parent, false) || !identity(parent, old.parent, false)) return false;
    struct stat st{};
    if (lstat(old.box.c_str(), &st)) return errno == ENOENT;
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077) ||
        !identity(old.box, old.container, false) || !identity(journal, record) ||
        !identity(file, m.before) || !identity(m.from, m.tree)) return false;
    Migration prior;
    prior.from = m.from;
    prior.tree = m.tree;
    prior.targetParent = old.parent;
    auto &c = prior.copy;
    c.box = old.box;
    c.container = old.container;
    c.entries = m.copy.entries;
    for (auto &[suffix, e] : c.entries) e.target = e.partial = {};
    c.entries.at("").target = old.tree;
    if (!lstat(c.work().c_str(), &st)) {
        if (!identity(c.work(), old.tree) || !bind_partial(prior) || !identity(c.work(), old.tree) ||
            !clean_tree(prior, true, file, m.before)) return false;
    } else if (errno != ENOENT) return false;
    file_version_t live{};
    return !szpont_lversion(old.box.c_str(), &live) && same(live, old.container, false) &&
           discard_if(old.box, live, [&] { return identity(parent, old.parent, false) && identity(journal, record); });
}
