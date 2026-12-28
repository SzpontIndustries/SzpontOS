// The snapshot is preorder. Project it twice, keeping a directory in both
// projections only when it has descendants on both sides of the selection.
Result select_branches(Progress &p, Request &request, TransferPlan &plan, Result &report) {
    auto &tree = plan.tree;
    if (request.sources.size() != 1 || request.operation != Operation::Copy || tree.size() < 2) {
        request.branch_rows.clear();
        return ok();
    }
    struct Cost {
        size_t bytes{}, count{1}, depth{}, selected_count{};
        bool enabled{}, selected{}, held{}, visible{}, open{};
    };
    std::vector<Cost> costs(tree.size());
    for (size_t i = 0; i < tree.size(); ++i) {
        if (p.stop) return cancelled();
        const auto &e = tree[i];
        auto &c = costs[i];
        const auto &parent = costs[e.parent];
        c.depth = i ? parent.depth + 1 : 0;
        c.visible = !i || (parent.visible && parent.open);
        auto open = request.expanded.find(e.suffix);
        c.open = open == request.expanded.end() ? !i : open->second;
        auto choice = request.included.find(e.suffix);
        c.enabled = choice == request.included.end() ? !i || parent.enabled : choice->second;
        c.bytes = payload(e);
    }
    for (size_t i = tree.size(); i-- > 0;) {
        auto &c = costs[i];
        if (c.count == 1) { c.selected = c.enabled; c.held = !c.enabled; }
        if (c.selected) ++c.selected_count;
        if (!i) break;
        auto &parent = costs[tree[i].parent];
        parent.selected |= c.selected;
        parent.held |= c.held;
        parent.count += c.count;
        parent.selected_count += c.selected_count;
        parent.bytes += c.bytes;
    }
    auto &rows = request.branch_rows;
    std::string focus;
    bool disclosure = false;
    if (request.review_focus < rows.size()) {
        focus = rows[request.review_focus].suffix;
        disclosure = rows[request.review_focus].disclosure;
    }
    rows.clear();
    request.review_focus = 0;
    for (size_t i = 0; i < tree.size(); ++i) {
        const auto &c = costs[i];
        if (!c.visible) continue;
        const auto &path = tree[i].suffix;
        std::string indent(std::min<size_t>(c.depth, 12) * 2, ' ');
        auto label = encode_path(i ? path.substr(path.rfind('/') + 1) : request.sources.front().path);
        auto row = [&](bool expand, bool state, std::string text) {
            if (path == focus && disclosure == expand) request.review_focus = rows.size();
            rows.push_back({path, expand, state});
            report.report.push_back(indent + text);
        };
        row(false, c.selected && !c.held, std::string(!c.selected ? "[ ] " : c.held ? "[~] " : "[x] ") + label +
            " · " + std::to_string(c.selected_count) + "/" + std::to_string(c.count) + " entries · " +
            std::to_string(c.bytes) + " B logical" +
            (S_ISREG(tree[i].st.st_mode) && tree[i].st.st_nlink > 1 ? " · hard link" : ""));
        if (c.count > 1) row(true, c.open, c.open ? "  − Collapse" : "  + Expand");
    }
    if (!costs.front().selected) return fail(EINVAL, "Select at least one branch");
    if (!costs.front().held) return ok();
    // Each projection gets local owner indices. On resume, index_copies
    // supplies the verified owner for aliases already published in part one.
    Tree now;
    std::vector<size_t> current(tree.size()), pending(tree.size());
    for (size_t i = 0; i < tree.size(); ++i) {
        auto append = [&](Tree &out, std::vector<size_t> &indices) {
            indices[i] = out.size();
            auto &entry = out.emplace_back(tree[i]);
            entry.parent = indices[entry.parent];
            entry.first = entry.staged_owner = indices[i];
        };
        if (costs[i].selected) {
            append(now, current);
            now.back().shared_parent = costs[i].held;
        }
        if (costs[i].held) append(plan.later, pending);
    }
    plan.subset = true;
    tree.swap(now);
    return ok();
}
