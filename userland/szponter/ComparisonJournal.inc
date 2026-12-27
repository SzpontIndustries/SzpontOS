// SZU6 stores a direction per row; Skipped is a terminal decision. SZU5
// stored one direction for the queue. Both keep the active copy in the same
// envelope. A promotion can never retire the transfer without its receipt.
using SyncState = Comparison::State;
constexpr size_t comparison_limit = 8192;

bool archive_comparison(Archive &a, Comparison &data, TransferLog &log, const std::string &dir,
                        bool legacy = false) {
    for (auto &root : data.roots)
        if (!a.path(root.path) || !a.version(root.version) || inside(root.path, dir) ||
            reserved_trash_path(root.path)) return false;
    auto &left = data.roots[0], &right = data.roots[1];
    size_t count = data.rows.size();
    unsigned global{};
    if (inside(left.path, right.path) || inside(right.path, left.path) || same_object(left.version, right.version) ||
        (legacy && (!a.number(global) || global > 1)) || !a.number(data.boot_cookie) ||
        !a.number(count) || !count || count > comparison_limit) return false;
    bool linked = false, files = false;
    auto it = data.rows.begin();
    for (size_t i = 0; i < count; ++i) {
        std::string path = a.reading ? "" : it->first;
        if (!a.text(path) || path.empty() || path.front() == '/') return false;
        if (a.reading) {
            auto entry = data.rows.try_emplace(path);
            if (!entry.second) return false;
            it = entry.first;
        }
        auto &row = (it++)->second;
        auto slash = path.rfind('/');
        if (!tree_component(path.substr(slash + 1))) return false;
        Comparison::Row *parent = nullptr;
        if (slash != path.npos) {
            auto found = data.rows.find(path.substr(0, slash));
            if (found == data.rows.end() || found->second.state < SyncState::Existing) return false;
            parent = &found->second;
        }
        if (!a.number(row.state) || row.state > SyncState::Created) return false;
        if (legacy) row.from = global;
        else if (!a.number(row.from) || row.from > 1) return false;
        const unsigned from = row.from, to = 1 - from;
        bool folder = row.state >= SyncState::Existing;
        files |= !folder;
        for (unsigned side = 0; side < 2; ++side) {
            auto full = data.roots[side].path + "/" + path;
            auto &v = row.sides[side].version;
            if (!fits(full) || inside(full, dir) || reserved_trash_path(full) || !a.version(v, side == to) ||
                (v.filesystem && (v.filesystem != data.roots[side].version.filesystem ||
                 (parent && !parent->sides[side].version.filesystem)))) return false;
            if (a.reading) row.sides[side].mode = v.filesystem ? (folder ? S_IFDIR : S_IFREG) : 0;
        }
        auto &target = row.sides[to].version;
        if (folder && bool(target.filesystem) != (row.state != SyncState::Missing && row.state != SyncState::Creating))
            return false;
        if (row.state == SyncState::Done) {
            auto &pub = row.publication;
            if (!a.text(pub.path, component_limit) || !tree_component(pub.path) || !a.version(pub.version) ||
                pub.version.filesystem != data.roots[to].version.filesystem) return false;
        }
        if (row.state != SyncState::Active) continue;
        if (linked || !log.id || log.batch || log.operation != Operation::Copy || log.items.size() != 1) return false;
        linked = true;
        auto &item = log.items.front();
        auto &plan = *item.plan;
        auto expected = [&](unsigned side) { return parent ? parent->sides[side].version : data.roots[side].version; };
        if (item.source.path != data.roots[from].path + "/" + path || item.target != data.roots[to].path + "/" + path ||
            !same(item.source.version, row.sides[from].version) || plan.tree.size() != 1 ||
            !S_ISREG(plan.tree.front().st.st_mode) || !same_object(expected(from), plan.source_parent.version) ||
            !same_object(expected(to), plan.destination_parent.version)) return false;
        if (!plan.steps.empty()) {
            auto &step = plan.steps.front();
            if (step.replace.filesystem && !same(step.replace, target)) return false;
        }
    }
    return files && linked == bool(log.id);
}

Result guard_boot(TransferLog &, bool);
Result comparison_boot(Comparison &data, bool fresh) {
    TransferLog guard;
    auto &item = guard.items.emplace_back();
    item.source.version = item.plan->source_parent.version = data.roots[0].version;
    item.plan->destination_parent.version = data.roots[1].version;
    guard.boot_cookie = data.boot_cookie;
    auto r = guard_boot(guard, fresh);
    if (r.ok) data.boot_cookie = guard.boot_cookie;
    return r;
}
