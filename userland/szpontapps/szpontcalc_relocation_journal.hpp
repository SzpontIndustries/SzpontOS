/* Durable, per-account SzpontCalc project binding repair.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_recent.hpp"

namespace CalcDocument {

struct ProjectRepair {
    size_t repaired{}, skipped{};
    std::string error;
    bool pending{};

    // Empty selection resumes the already approved operation. Never generate
    // new mappings during replay, or persist worksheet/draft content here.
    static ProjectRepair run(std::vector<ProjectMove> moves = {}) {
        ProjectRepair result;
        Recent recent;
        result.error = recent.update(Recent::Change::Read, {}, {}, [&](Recent &registry, Target &history, int dir) {
            auto &journal = registry.pending;
            result.pending = journal.version.has_value();
            if (result.pending) {
                if (!moves.empty()) return std::string("Resume the pending project repair first.");
                std::string bytes;
                auto error = read_sheet(journal, bytes, max_size);
                if (!error.empty()) return error;
                if (!decode(bytes, moves)) return std::string("Invalid project repair journal. Kept for inspection.");
                error = confirm_sync(journal);
                if (!error.empty()) return error;
            } else {
                if (moves.empty()) return std::string("No pending project repair.");
                for (auto &move : moves) {
                    auto state = inspect_move(move);
                    if (state != move.state || !move.eligible())
                        return std::string("A destination changed. Rebuild the project preview.");
                    if (!move.draft.version && (find(registry, move.to.path) != registry.entries.end() ||
                        !has_source(registry, move))) return std::string("Worksheet history changed. Rebuild the preview.");
                }
                auto bytes = encode(moves);
                bool published;
                Descriptor lease(-1);
                auto error = save_sheet(journal, bytes, published, &lease);
                result.pending = published;
                if (!error.empty()) return error;
            }

            bool history_changed = false;
            for (auto &move : moves) {
                if (!move.draft.version) {
                    auto to = find(registry, move.to.path);
                    if (to != registry.entries.end() && same_binding(to->target, move.binding())) {
                        ++result.repaired;
                        continue;
                    }
                    if (inspect_move(move) != move.state || !has_source(registry, move) || to != registry.entries.end()) {
                        ++result.skipped;
                        continue;
                    }
                    find(registry, move.from.path)->target = move.binding(); // preserve position and current pin
                    history_changed = true;
                    ++result.repaired;
                    continue;
                }

                auto file = move.draft;
                if (!Draft::owns_path(file)) return std::string("Private drafts folder changed. Repair paused.");
                file_version_t now{};
                if (szpont_lversion(file.path.c_str(), &now)) {
                    if (errno != ENOENT) return std::string("Cannot inspect a private draft. Repair paused.");
                    ++result.skipped;
                    continue;
                }
                file.version = now;
                Draft lease;
                Snapshot snapshot;
                std::string bytes;
                if (!lease.acquire(file, snapshot, &bytes)) {
                    if (!same_draft(file, move.draft)) { ++result.skipped; continue; }
                    return std::string("A selected draft is busy or unavailable. Close it and resume the repair.");
                }
                if (same_binding(snapshot.target, move.binding())) {
                    auto error = confirm_sync(file);
                    if (!error.empty()) return error;
                } else {
                    if (!same_draft(file, move.draft) || !same_binding(snapshot.target, move.from) ||
                        inspect_move(move) != move.state) { ++result.skipped; continue; }
                    if (!lease.rebind(std::move(bytes), move.from, move.binding()))
                        return std::string("Cannot update a private draft. Resume to retry.");
                }
                ++result.repaired;
            }
            if (history_changed) {
                auto error = registry.publish(history);
                if (!error.empty()) return error;
            } else if (history.version) {
                auto error = confirm_sync(history);
                if (!error.empty()) return error;
            }

            for (int attempt = 0; attempt < 4; ++attempt) {
                auto epoch = szpont_tree_epoch();
                file_version_t parent{};
                if (fversion(dir, &parent) || !same(parent, journal.parent)) break;
                if (!szpont_publish_sibling(journal.path.c_str(), nullptr, &*journal.version, nullptr, &parent, epoch)) {
                    result.pending = false;
                    return fsync(dir) ? std::string("Repair applied; journal cleanup could not be synced.") : std::string{};
                }
                if (errno != EAGAIN) break;
            }
            return std::string("Cannot clear the completed journal. Resume to retry cleanup.");
        });
        return result;
    }

private:
    static constexpr size_t max_size = ProjectPlan::limit * (3 * 4096 + 32 * sizeof(size_t));

    static std::vector<Recent::Entry>::iterator find(Recent &recent, const std::string &path) {
        return std::find_if(recent.entries.begin(), recent.entries.end(), [&](const auto &entry) {
            return entry.target.path == path;
        });
    }

    static bool has_source(Recent &recent, const ProjectMove &move) {
        auto item = find(recent, move.from.path);
        return item != recent.entries.end() && same_binding(item->target, move.from);
    }

    static bool same_draft(const Target &a, const Target &b) {
        return a.path == b.path && same(a.parent, b.parent) && a.version && b.version && same(*a.version, *b.version);
    }

    static std::string encode(const std::vector<ProjectMove> &moves) {
        std::string bytes = "SZCMOV01";
        auto put = [&](size_t n) { bytes.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        auto version = [&](const file_version_t &v) {
            put(v.filesystem); put(v.inode); put(v.generation); put(v.changes);
        };
        auto target = [&](const Target &t) {
            put(t.path.size()); bytes += t.path;
            version(t.parent); version(*t.version);
        };
        put(moves.size());
        for (const auto &move : moves) {
            put(move.draft.version.has_value());
            target(move.from);
            target(move.to);
            if (move.draft.version) target(move.draft);
        }
        put(HistoryCodec::checksum(bytes));
        return bytes;
    }

    static bool decode(const std::string &bytes, std::vector<ProjectMove> &moves) {
        if (bytes.compare(0, 8, "SZCMOV01")) return false;
        size_t pos = 8;
        auto get = [&](size_t &n) {
            if (bytes.size() - pos < sizeof(n)) return false;
            std::memcpy(&n, bytes.data() + pos, sizeof(n));
            pos += sizeof(n);
            return true;
        };
        auto version = [&](file_version_t &v) {
            return get(v.filesystem) && v.filesystem && get(v.inode) && get(v.generation) && get(v.changes);
        };
        auto target = [&](Target &t) {
            size_t length;
            if (!get(length) || length > 4096 || length > bytes.size() - pos) return false;
            t.path.assign(bytes, pos, length);
            pos += length;
            return plain_path(t.path) && version(t.parent) && version(t.version.emplace());
        };
        size_t count;
        if (!get(count) || !count || count > ProjectPlan::limit) return false;
        for (size_t i = 0; i < count; ++i) {
            ProjectMove move;
            size_t draft;
            if (!get(draft) || draft > 1 || !target(move.from) || !target(move.to) ||
                !same(*move.from.version, *move.to.version) || move.from.path == move.to.path ||
                (draft && !target(move.draft))) return false;
            move.state = move.from.version->changes == move.to.version->changes ? MoveState::Ready : MoveState::Changed;
            moves.push_back(std::move(move));
        }
        size_t checksum;
        return get(checksum) && pos == bytes.size() &&
               checksum == HistoryCodec::checksum(std::string_view(bytes).substr(0, pos - sizeof(checksum)));
    }
};
} // namespace CalcDocument
