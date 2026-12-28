/*
 * SzpontOS text editor
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <SzpontUI/SzpontUI.hpp>
#include <X11/keysym.h>
#include <SzpontUI/Widgets/TextArea.hpp>
#include <SzpontUI/Core/String.hpp>
#include "szpontedit_document.hpp"
#include "szpontedit_archive_filter.hpp"
#include "szpontedit_locale.hpp"
#include "szpontedit_buffer_history.hpp"
#include "szpontedit_save_batch.hpp"
#include "szpontedit_file_list.hpp"
#include "szpontedit_collection_export.hpp"
#include "szpontedit_positions_export.hpp"
#include "szpontedit_recent_export.hpp"
#include "szpontedit_clipboard.hpp"
#include "szpontedit_project_scan.hpp"
#include "szpontedit_session_relocation.hpp"
#include "szpontedit_workspaces.hpp"
#include "../szpontdesktop/include/DocumentLaunch.hpp"
#include "../szpontdesktop/include/NanoCompletion.hpp"
#include "../szpontdesktop/include/XdgApp.hpp"
#ifdef __szpontos__
// The C++ toolchain also exposes bits/regex.h on its include path.
#include "../../libc/include/regex.h"
#else
#include <regex.h>
#endif
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <strings.h>
#include <string_view>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <wchar.h>
#include <time.h>
#include <unistd.h>
#include <utility>
#include <X11/Xlib.h>

namespace {

using namespace SzpontUI;
using namespace SzpontEdit;
using Button = EditorButton;
using ListBox = EditorList;
using TextBox = EditorField;
using DialogPanel = EditorDialog;

struct CollectionScan final : SearchTask {
    FilePicker::OpenFile source;
    std::string base;
    file_version_t directory{};
    std::shared_ptr<ExportProgress> progress;
    FileList selection;
    std::vector<std::string> replay;
    std::vector<FileList::File> folders;
    std::set<std::string> stale;
    unsigned depth{1};
    bool accepting{};
    std::string error;

    void run() override {
        constexpr auto changed = "List changed or unavailable. Import it again.";
        const bool pinned = replay.empty() && !(accepting && selection.matches && !source.version.filesystem);
        if (pinned && !ClipboardScan::current(source)) {
            error = changed;
            return;
        }
        if (!accepting) {
            constexpr std::string_view suffix = ".positions0";
            bool positioned = replay.empty() && source.path.size() >= suffix.size() &&
                source.path.compare(source.path.size() - suffix.size(), suffix.size(), suffix) == 0;
            if (auto issue = selection.read_from(source.path, positioned, &source.version, progress.get(), base, &directory,
                                                 replay.empty() ? nullptr : &replay))
                error = issue;
            else if (!positioned && !selection.matches) ProjectScan(selection, *progress).run(folders, depth);
        } else {
            // A position can route straight to a live buffer without an Open job.
            FileList valid;
            valid.project = selection.project;
            for (size_t i = 0; i < selection.files.size(); ++i) {
                if (progress->state == ExportProgress::Cancelled) return;
                auto &file = selection.files[i];
                if (!FileList::current(valid.project, file) || !ClipboardScan::current(file)) {
                    if (selection.positions.empty()) {
                        stale.insert(file.path);
                        valid.issue("File or folder changed since preview", file.path, EAGAIN);
                        continue;
                    }
                    if (valid.project) {
                        error = "Project changed. Refresh or choose another folder.";
                        return;
                    }
                    valid.problems.push_back({msg_id("File or folder changed since preview"), display_path(file.path), ":file"});
                    continue;
                }
                valid.files.push_back(std::move(file));
                if (!selection.positions.empty()) valid.positions.push_back(std::move(selection.positions[i]));
            }
            selection = std::move(valid);
        }
        if (pinned && !ClipboardScan::current(source)) error = changed;
    }
};

// regexec limits individual searches. Bound repeated suffix scans too, e.g.
// a.*b|a on a long line of 'a', and never publish a partial match list.
static uint64_t search_millis() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint64_t(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

class RegexSearch {
public:
    using Area = SzpontUI::TextArea;
    RegexSearch(const std::string &query, bool match_case, bool literal = false);
    ~RegexSearch();
    RegexSearch(const RegexSearch &) = delete;
    RegexSearch &operator=(const RegexSearch &) = delete;
    const std::string &error() const { return error_; }
    void index(const std::string &text, size_t start, size_t end, std::vector<Area::Match> &hits,
               size_t limit = Area::max_bytes + 1);
    bool prepare(const Buffer &buffer, const Area::Match *hits, size_t count, std::string_view replacement,
                 Area::Replacement &edit, std::string &error) const;
    bool prepare_document(const Buffer &buffer, const std::vector<Area::Match> &hits, const std::string &replacement,
                          Area::Replacement &edit, std::string &error) {
        start_ = 0;
        end_ = buffer.text.size();
        return prepare(buffer, hits.data(), hits.size(), replacement, edit, error);
    }
private:
    regex_t expression_{};
    bool compiled_{};
    bool match_case_{};
    std::vector<uint32_t> literal_;
    size_t start_{}, end_{};
    std::string error_;
};

static std::string regex_error(int code, const regex_t &expression) {
    char message[160];
    regerror(code, &expression, message, sizeof(message));
    return msg_id("Regex: ") + msg_id(message);
}

// Match TextArea's Polish canonical equivalents without normalizing the
// source: selections and separator maps need the original byte offsets.
static uint32_t literal_unit(std::string_view text, size_t &pos, bool exact) {
    auto cp = StringUtils::decode_utf8(text, pos);
    constexpr std::u32string_view upper = U"ĄĆĘŃÓŚŹŻŁ", lower = U"ąćęńóśźżł";
    if (cp >= 128) {
        auto i = upper.find(cp);
        return !exact && i != upper.npos ? lower[i] : cp;
    }
    bool capital = cp >= 'A' && cp <= 'Z';
    auto base = capital ? cp + 32 : cp;
    if (pos < text.size() && (unsigned char)text[pos] >= 128) {
        size_t next = pos;
        auto mark = StringUtils::decode_utf8(text, next);
        constexpr std::u32string_view bases = U"acenoszz", marks = U"\u0328\u0301\u0328\u0301\u0301\u0301\u0301\u0307";
        for (size_t i = 0; i < bases.size(); ++i) {
            if (base == bases[i] && (mark == 0x341 ? 0x301 : mark) == marks[i]) {
                pos = next;
                return exact && capital ? upper[i] : lower[i];
            }
        }
    }
    return exact ? cp : base;
}

RegexSearch::RegexSearch(const std::string &query, bool match_case, bool literal) : match_case_(match_case) {
    if (query.empty()) return;
    if (!literal && query.size() > 4096) {
        error_ = "Regex exceeds 4096 bytes.";
        return;
    }
    if (!SzpontUI::Utf8::valid(query) || query.find('\0') != query.npos) {
        error_ = "Invalid UTF-8 pattern.";
        return;
    }
    if (literal) {
        for (size_t i = 0; i < query.size();) literal_.push_back(literal_unit(query, i, match_case));
        return;
    }
    // The search field is single-line; expose logical breaks and tabs.
    std::string pattern;
    for (size_t i = 0; i < query.size(); ++i) {
        if (query[i] != '\\' || i + 1 == query.size()) pattern += query[i];
        else {
            char escaped = query[++i];
            if (escaped == 'n' || escaped == 't') pattern += escaped == 'n' ? '\n' : '\t';
            else { pattern += '\\'; pattern += escaped; }
        }
    }
    int code = regcomp(&expression_, pattern.c_str(), REG_EXTENDED | REG_NEWLINE | (match_case ? 0 : REG_ICASE));
    compiled_ = code == 0;
    if (code) error_ = regex_error(code, expression_);
}

RegexSearch::~RegexSearch() {
    if (compiled_) regfree(&expression_);
}

void RegexSearch::index(const std::string &text, size_t start, size_t end, std::vector<Area::Match> &hits, size_t limit) {
    hits.clear();
    if (!compiled_ && literal_.empty()) return;
    error_.clear();
    start_ = start;
    end_ = end;
    if (!literal_.empty()) {
        const auto &p = literal_;
        if (p.size() > end - start) return;
        std::vector<uint32_t> prefix(p.size()), offsets(p.size());
        for (size_t i = 1, n = 0; i < p.size(); ++i) {
            while (n && p[i] != p[n]) n = prefix[n - 1];
            if (p[i] == p[n]) ++n;
            prefix[i] = n;
        }
        auto source = std::string_view(text).substr(0, end);
        for (size_t i = start, n = 0, slot = 0; i < end;) {
            offsets[slot++] = i;
            if (slot == p.size()) slot = 0;
            auto c = literal_unit(source, i, match_case_);
            while (n && p[n] != c) n = prefix[n - 1];
            if (p[n] == c) ++n;
            if (n != p.size()) continue;
            n = prefix[n - 1];
            if (!Utf8::grapheme_boundary(text, offsets[slot]) || !Utf8::grapheme_boundary(text, i)) continue;
            if (hits.size() == limit) { error_ = "Too many results. Narrow the search."; hits.clear(); return; }
            hits.push_back({offsets[slot], uint32_t(i)});
            n = 0;
        }
        return;
    }
    const auto deadline = search_millis() + 500;
    // Keep the same base throughout so ^ and word boundaries see the
    // preceding character even when continuing after an earlier hit.
    for (size_t pos = start; pos <= end;) {
        regmatch_t m{regoff_t(pos - start), regoff_t(end - start)};
        int code = regexec(&expression_, text.c_str() + start, 1, &m, REG_STARTEND);
        if (search_millis() > deadline) {
            error_ = "Regex time limit. Narrow the search.";
            hits.clear();
            return;
        }
        if (code == REG_NOMATCH) break;
        if (code) {
            error_ = regex_error(code, expression_);
            hits.clear();
            return;
        }
        size_t a = start + m.rm_so, b = start + m.rm_eo;
        if (Utf8::grapheme_boundary(text, a) && Utf8::grapheme_boundary(text, b)) {
            if (hits.size() == limit) { error_ = "Too many results. Narrow the search."; hits.clear(); return; }
            hits.push_back({uint32_t(a), uint32_t(b)});
            if (b > a) { pos = b; continue; }
        }
        if (a == end) break;
        pos = Utf8::next_grapheme(text, a);
    }
}

bool RegexSearch::prepare(const Buffer &buffer, const Area::Match *hits, size_t count, std::string_view replacement,
                          Area::Replacement &edit, std::string &error) const {
    if ((!compiled_ && literal_.empty()) || !error_.empty() || !count || end_ > buffer.text.size()) {
        error = error_.empty() ? "No match found." : error_;
        return false;
    }
    if (replacement.size() > 65536) {
        error = "Replacement template exceeds 65536 bytes.";
        return false;
    }
    struct Part { unsigned group; std::string literal; };
    std::vector<Part> parts;
    unsigned groups = 0;
    for (size_t i = 0; i < replacement.size(); ++i) {
        char c = replacement[i];
        if (compiled_ && (c == '$' || c == '\\') && i + 1 < replacement.size()) {
            char next = replacement[i + 1];
            if (next >= '0' && next <= '9') {
                unsigned group = next - '0';
                if (group > expression_.re_nsub) { error = "Unknown capture group."; return false; }
                parts.push_back({group, {}});
                groups = std::max(groups, group);
                ++i;
                continue;
            }
            if (next == c || (c == '\\' && next == '$')) { ++i; c = next; }
            else if (c == '\\' && (next == 'n' || next == 't')) { ++i; c = next == 'n' ? '\n' : '\t'; }
        }
        if (parts.empty() || parts.back().literal.empty()) parts.push_back({0, {}});
        parts.back().literal += c;
    }
    const auto &source = buffer.text;
    const size_t first = hits[0].start, last = hits[count - 1].end;
    const size_t limit = Area::max_bytes - (source.size() - (last - first));
    auto breaks = [&](size_t a, size_t b) { return std::count(source.begin() + a, source.begin() + b, '\n'); };
    size_t line = breaks(0, first), initial = line, copied = first;
    edit = {};
    edit.lengths.reserve(count);
    error = "Replacement exceeds the document limit.";
    const auto deadline = search_millis() + 1000;
    for (size_t i = 0; i < count; ++i) {
        if (search_millis() > deadline) {
            error = "Replacement time limit. Narrow the search.";
            return false;
        }
        auto [a, b] = hits[i];
        if (a - copied > limit - edit.text.size()) return false;
        edit.text.append(source, copied, a - copied);
        size_t gap = breaks(copied, a);
        edit.metadata.after.append(buffer.endings, line, gap);
        line += gap;
        size_t offset = edit.text.size();
        regmatch_t captures[10]{{regoff_t(a - start_), regoff_t(b - start_)}};
        if (groups) {
            // Replay only when subgroups are requested, against the original
            // scope (not an isolated substring with artificial boundaries).
            captures[0].rm_eo = end_ - start_;
            int code = regexec(&expression_, source.c_str() + start_, groups + 1, captures, REG_STARTEND);
            if (code || start_ + captures[0].rm_so != a || start_ + captures[0].rm_eo != b) {
                error = code ? regex_error(code, expression_) : "Search results changed.";
                return false;
            }
        }
        size_t lines[10]{}, separators[10]{};
        bool mapped[10]{};
        for (const auto &part : parts) {
            if (!part.literal.empty()) {
                if (part.literal.size() > limit - edit.text.size()) return false;
                edit.text += part.literal;
                edit.metadata.after.append(std::count(part.literal.begin(), part.literal.end(), '\n'), buffer.preferred);
            } else {
                auto capture = captures[part.group];
                if (capture.rm_so < 0) continue;
                size_t begin = start_ + capture.rm_so, end = start_ + capture.rm_eo;
                if (end - begin > limit - edit.text.size()) return false;
                edit.text.append(source, begin, end - begin);
                if (!mapped[part.group]) {
                    lines[part.group] = line + breaks(a, begin);
                    separators[part.group] = breaks(begin, end);
                    mapped[part.group] = true;
                }
                edit.metadata.after.append(buffer.endings, lines[part.group], separators[part.group]);
            }
        }
        edit.lengths.push_back(edit.text.size() - offset);
        line += breaks(a, b);
        copied = b;
    }
    edit.metadata.before = buffer.endings.substr(initial, line - initial);
    Buffer candidate = buffer;
    candidate.text.replace(first, last - first, edit.text);
    candidate.endings.replace(initial, line - initial, edit.metadata.after);
    error.clear();
    return candidate.valid_edit(error);
}

struct TabSearch final : SearchTask {
    struct Group {
        unsigned long id, generation, revision, watch;
        std::shared_ptr<const Document> base;
        Buffer buffer;
        std::vector<TextArea::Match> hits;
        TextArea::Replacement edit;
        size_t header{};
        bool unchanged{};
    };
    struct Row {
        size_t group, hit;
        bool marked;
        ListEntry entry;
    };
    std::vector<Group> groups;
    std::vector<Row> rows;
    std::string query, replacement, error;
    unsigned long origin{};
    bool regex{}, match_case{}, preview{}, applying{}, bookmarks{}, mixed{};
    size_t count{};

    static std::string sample(std::string_view value) {
        if (value.empty()) return msg_id("(empty)");
        std::string result;
        for (size_t i = 0; i < value.size();) {
            if (i >= 96) { result += "…"; break; }
            size_t start = i;
            auto c = StringUtils::decode_utf8(value, i);
            if (c == '\n') result += "\\n";
            else if (c == '\t') result += "\\t";
            else if (c == '\\') result += "\\\\";
            else result.append(value, start, i - start);
        }
        return result;
    }

    void run() override try {
        const auto deadline = search_millis() + 4000;
        RegexSearch search(query, match_case, !regex);
        if (!search.error().empty()) { error = search.error(); return; }
        count = 0;
        for (size_t g = 0; g < groups.size(); ++g) {
            if (search_millis() > deadline) { error = "Search time limit. Narrow the search."; return; }
            auto &doc = groups[g];
            auto &hits = doc.hits;
            const auto &text = doc.buffer.text;
            if (applying) {
                size_t used = 0;
                for (size_t i = 0; i < hits.size(); ++i)
                    if (rows[doc.header + 1 + i].marked) hits[used++] = hits[i];
                hits.resize(used);
            } else {
                search.index(text, 0, text.size(), hits, 20000 - count);
                if (!search.error().empty()) { error = search.error(); return; }
            }
            if (hits.empty()) { doc.buffer = {}; continue; }
            count += hits.size();
            if (preview && !search.prepare_document(doc.buffer, hits, replacement, doc.edit, error)) return;
            if (applying) {
                if (doc.edit.metadata.before == doc.edit.metadata.after &&
                    !text.compare(hits.front().start, hits.back().end - hits.front().start, doc.edit.text)) {
                    count -= hits.size();
                    doc.unchanged = true;
                }
                continue;
            }

            doc.header = rows.size();
            auto name = doc.base->path.empty() ? msg_id("Untitled ") + std::to_string(doc.id) : doc.base->path;
            rows.push_back({g, std::string::npos, true, {name, std::to_string(hits.size()) + msg_id(" matches"), ":file"}});
            size_t line = 1, last = 0, offset = 0;
            for (size_t i = 0; i < hits.size(); ++i) {
                auto [a, b] = hits[i];
                line += std::count(text.begin() + last, text.begin() + a, '\n');
                auto title = "  " + std::to_string(line) + ": " + sample(std::string_view(text).substr(a, b - a));
                std::string detail;
                if (preview) {
                    if (i) offset += a - hits[i - 1].end;
                    detail = "→ " + sample(std::string_view(doc.edit.text).substr(offset, doc.edit.lengths[i]));
                    offset += doc.edit.lengths[i];
                } else detail = sample(std::string_view(text).substr(a));
                rows.push_back({g, i, true, {std::move(title), std::move(detail), {}}});
                last = a;
            }
            doc.edit = {};
            if (!preview) doc.buffer = {};
        }
        if (!count) error = applying ? "No changes needed." : "No match found.";
    } catch (const std::bad_alloc &) {
        error = "Out of memory";
    }
};

bool parse_position(std::string_view input, Position &position) {
    auto positive = [](std::string_view field, size_t &value) {
        const auto end = field.data() + field.size();
        const auto result = std::from_chars(field.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end && value != 0;
    };
    const auto colon = input.find(':');
    Position parsed;
    if (!positive(input.substr(0, colon), parsed.line) ||
        (colon != input.npos && !positive(input.substr(colon + 1), parsed.column))) return false;
    position = parsed;
    return true;
}

// A separate, read-only focus scope. No preview text enters the editor's
// selection, undo stack, clipboard handling or recovery callbacks.
class ReviewPanel final : public Widget {
public:
    std::function<void(std::shared_ptr<const ConflictReview>)> checkpoint;
    ReviewPanel() : Widget("ReviewPanel") {
        for (auto &button : {previous_, next_, keep, copy, reload, overwrite, local_, disk_, both_, merge, mark_, apply, group, all_, none_, patch}) add_child(button);
        all_->set_visible(false);
        none_->set_visible(false);
        all_->on_click.connect([this]() { mark_patch(true); });
        none_->on_click.connect([this]() { mark_patch(false); });
        mark_->on_click.connect([this]() {
            auto &item = (preview_ ? preview_ : job_)->fragments[index_];
            item.selected = !item.selected;
            refresh();
        });
        local_->on_click.connect([this]() { choose(Resolution::Local); });
        disk_->on_click.connect([this]() { choose(Resolution::Disk); });
        both_->on_click.connect([this]() { choose(Resolution::Both); });
        previous_->on_click.connect([this]() { step(-1); });
        next_->on_click.connect([this]() { step(1); });
        overwrite->set_style(ButtonStyle::Danger);
        set_visible(false);
    }

    void present(std::unique_ptr<FileJob> job) {
        job_ = std::move(job);
        patch_status_.clear();
        patch->set_visible(job_->op == Operation::Compare);
        patch->set_enabled(true);
        draft_status_ = job_->review ? "Saving draft…" : "";
        bool pair = job_->op == Operation::CompareDocument;
        const bool project = bool(job_->project_patch);
        all_->set_visible(project);
        none_->set_visible(project);
        all_->set_text(project ? "Mark matching in file" : "Select all");
        none_->set_text(project ? "Clear file" : "Clear all");
        for (auto &button : {copy, reload, overwrite, local_, disk_, both_, merge}) button->set_visible(!pair);
        disk_->set_text(job_->nano_base ? "nano" : "Disk");
        both_->set_text(job_->nano_base ? "Both (L+N)" : "Both (L+D)");
        if (job_->nano_base) {
            for (auto &button : {local_, disk_, both_, merge}) button->set_visible(true);
            nano_notice(job_->inspection);
        }
        copy->set_visible(!pair || job_->version_preview || job_->nano_store);
        copy->set_text(job_->nano_store ? "Keep both" :
                       job_->version_preview ? "Open copy" : "Save copy");
        for (auto &button : {mark_, apply, group}) button->set_visible(pair && !job_->version_preview && !job_->nano_base);
        apply->set_text(job_->version_preview ? "Restore to buffer…" : "Apply this");
        if (job_->version_preview) apply->set_visible(job_->selected_version.restorable);
        arrange(bounds());
        index_ = first_ = offset_ = 0;
        reload->set_enabled(true);
        overwrite->set_text(job_->offer_split ? "Split link…" : "Overwrite");
        overwrite->set_enabled(job_->offer_split || (job_->overwrite_blocked.empty() &&
            (pair || !job_->base->recovered || job_->base->same_identity(job_->document))));
        previous_->set_enabled(job_->fragments.size() > 1);
        next_->set_enabled(job_->fragments.size() > 1);
        if (job_->review) index_ = int(job_->review->active);
        if (job_->nano_base) {
            for (size_t i = 0; i < job_->fragments.size(); ++i)
                if (job_->fragments[i].resolution == Resolution::Pending) { index_ = int(i); break; }
        }
        refresh();
        set_visible(true);
        window()->set_focus_scope(this);
        if (job_->merge_requested && merge->is_enabled()) merge->set_focus();
        else keep->set_focus();
        update();
    }

    bool uses_source(unsigned long id) const {
        if (!job_) return false;
        if (job_->project_patch) {
            for (const auto &file : job_->project_patch->files) if (file.id == id) return true;
        }
        return job_->source_tab == id;
    }

    const FileJob *review() const { return job_.get(); }
    const FileJob *preview() const { return preview_.get(); }
    bool publishing() const { return preview_ && !keep->is_enabled(); }
    void patch_status(std::string message, bool busy = false) {
        patch_status_ = std::move(message);
        patch->set_enabled(!busy && reload->is_enabled());
        keep->set_enabled(!busy || !preview_);
        if (preview_ && !choices_) refresh();
        update();
    }
    void back_patch() {
        if (!choices_) return show_patch(nullptr);
        preview_ = std::move(choices_);
        index_ = choice_index_;
        patch_controls();
    }
    void show_patch(std::unique_ptr<FileJob> preview) {
        if (preview && preview->patch_bytes) {
            choices_ = std::move(preview_);
            choice_index_ = index_;
        } else if (preview) saved_index_ = index_;
        else choices_.reset();
        preview_ = std::move(preview);
        index_ = preview_ ? 0 : saved_index_;
        patch_controls();
    }
    void patch_controls() {
        first_ = offset_ = 0;
        for (auto &button : {copy, reload, overwrite, local_, disk_, both_, merge}) button->set_visible(!preview_);
        for (auto &button : {mark_, all_, none_}) button->set_visible(preview_ && !choices_);
        keep->set_text(preview_ ? "Back" : "Keep local");
        patch->set_text(choices_ ? "Save patch…" : preview_ ?
                        ("Preview result") : "Export patch…");
        previous_->set_enabled(parts().size() > 1);
        next_->set_enabled(parts().size() > 1);
        patch_status(choices_ ? "Verified forward and reverse application." :
                     preview_ ? "Base → local · F3: next change" : "");
        arrange(bounds());
        refresh();
        keep->set_focus();
    }

    void draft_result(const FileJob &result) {
        if (!job_ || !result.review || result.review != job_->review) return;
        draft_status_ = result.error.empty() ? "Draft saved" : "Draft not confirmed — retrying";
        update();
    }

    void observe(const Inspection &disk) {
        if (!job_ || job_->inspection == disk || !reload->is_enabled()) return;
        if (job_->nano_base) {
            nano_notice(disk);
            return update();
        }
        if (job_->op == Operation::CompareDocument) return;
        job_->overwrite_blocked = "Disk changed again. Esc, then F7 to refresh.";
        overwrite->set_enabled(false);
        patch->set_enabled(false);
        patch_status_.clear();
        reload->set_enabled(false);
        refresh();
        keep->set_focus();
        update();
    }

    std::unique_ptr<FileJob> dismiss(bool single = false) {
        if (preview_) show_patch(nullptr);
        if (single) {
            for (auto &item : job_->fragments) item.selected = false;
            job_->fragments[index_].selected = true;
        }
        window()->set_focus_scope(nullptr);
        set_visible(false);
        return std::move(job_);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(8), row = ThemeManager::instance().control_height();
        int x = gap, y = gap;
        for (auto &button : {previous_, next_, keep, copy, reload, overwrite, local_, disk_, both_, merge, mark_, apply, group, all_, none_, patch}) {
            if (!button->is_visible()) continue;
            int w = std::min(std::max(1, width() - 2 * gap), button->measure(bounds.size()).width);
            if (x > gap && x + w + gap > width()) { x = gap; y += row + gap; }
            button->set_bounds({x, y, w, row});
            x += w + gap;
        }
        top_ = y + row + gap;
    }

    std::shared_ptr<Button> keep{std::make_shared<Button>("Keep local")};
    std::shared_ptr<Button> copy{std::make_shared<Button>("Save copy")};
    std::shared_ptr<Button> reload{std::make_shared<Button>("Reload")};
    std::shared_ptr<Button> overwrite{std::make_shared<Button>("Overwrite")};
    std::shared_ptr<Button> merge{std::make_shared<Button>("Merge")};
    std::shared_ptr<Button> apply{std::make_shared<Button>("Apply this")};
    std::shared_ptr<Button> group{std::make_shared<Button>("Apply marked")};
    std::shared_ptr<Button> patch{std::make_shared<Button>("Export patch…")};

protected:
    void on_key_down(KeyEvent &event) override {
        switch (event.keysym()) {
        case XK_Escape: keep->on_click(); break;
        case XK_F3: {
            int delta = event.modifiers().shift ? -1 : 1;
            if (job_->project_patch && event.modifiers().ctrl) {
                auto &files = job_->project_patch->files;
                int file = int(parts()[index_].source);
                delta = int(files[(file + int(files.size()) + delta) % files.size()].first) - index_;
            }
            step(delta);
            break;
        }
        case XK_Up: scroll(-1); break;
        case XK_Down: scroll(1); break;
        case XK_Page_Up: scroll(-page_); break;
        case XK_Page_Down: scroll(page_); break;
        case XK_Left: offset_ = std::max(0, offset_ - ui_px(40)); update(); break;
        case XK_Right: offset_ = std::min(ui_px(480), offset_ + ui_px(40)); update(); break;
        default: return;
        }
        event.accept();
    }
    void on_mouse_wheel(MouseEvent &event) override { scroll(event.wheel() * 3); event.accept(); }

    void on_paint(Painter &painter) override {
        if (!job_) return;
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, theme.surface());
        const int pad = ui_px(10), line = theme.mono_font().size() + ui_px(8);
        const int w = width() - 2 * pad;
        const auto &items = parts();
        std::string heading = ui_text("No text differences — check file identity and permissions.");
        if (!items.empty()) heading = ui_text("Change ") + std::to_string(index_ + 1) + " / " +
            std::to_string(items.size()) + " — " + render(items[index_].title);
        if (choices_) heading = ui_text("Result document · selected ") + render(items.front().title);
        else if (preview_) heading = (items[index_].selected ? "[x] " : "[ ] ") + heading +
            ui_text(" · selected: ") + std::to_string(selected_);
        if (job_->nano && !preview_) heading = ui_text("After nano · ") + heading;
        if (!preview_ && job_->restored_choices && job_->overwrite_blocked.empty())
            heading += ui_text(" — restored choices: ") + std::to_string(job_->restored_choices);
        if (pending_ && !preview_) heading += ui_text(" — unresolved: ") + std::to_string(pending_);
        if (!draft_status_.empty() && job_->overwrite_blocked.empty()) heading += " — " + render(draft_status_);
        if (job_->project_patch) {
            const auto &item = items[index_];
            const auto &file = job_->project_patch->files[item.source];
            heading = (item.mismatch ? ui_text("Context mismatch · ") : item.selected ? "[x] " : "[ ] ") +
                display_path(file.relative) + "  " + std::to_string(index_ - file.first + 1) + "/" +
                std::to_string(file.patch.hunks.size()) + " · " + render(item.title);
        } else if (job_->op == Operation::CompareDocument) {
            if (items.empty()) heading = ui_text("No text differences");
            heading += ui_text(" — Source: ") + (job_->version_preview ?
                ArchiveClock::current().caption(job_->selected_version.archived) + " · " + display_path(job_->selected_version.path) :
                job_->source_label.empty() ? job_->path : render(job_->source_label));
        }
        painter.draw_text({pad, top_, w, line}, heading, theme.default_font(), theme.text_primary());
        auto &blocked = job_->overwrite_blocked;
        painter.draw_text({pad, height() - line - pad, w, line},
            !patch_status_.empty() ? render(patch_status_) : blocked.empty() ? ui_text("F3 / Shift+F3: change    Arrows / PgUp / PgDn: scroll    Esc: keep local") : render(blocked),
            theme.caption_font(), blocked.empty() ? theme.text_secondary() : theme.danger());
        if (items.empty()) return;
        const auto &rows = items[index_].rows;
        page_ = std::max(1, (height() - pad - top_) / line - 2);
        first_ = std::min(first_, std::max(0, int(rows.size()) - page_));
        painter.push_clip({pad, top_ + line, w, page_ * line});
        for (int i = 0; i < page_ && first_ + i < int(rows.size()); ++i) {
            const auto &row = rows[first_ + i];
            bool label = !row.empty() && row.front() != ' ' && row.compare(0, 3, "↪") && row.find(" @ ") != row.npos;
            int shift = label ? 0 : offset_;
            painter.draw_text({pad - shift, top_ + (i + 1) * line, w + shift, line}, row.find('\0') == row.npos ? row : render(row),
                label ? theme.default_font() : theme.mono_font(), label ? theme.text_secondary() : theme.text_primary());
        }
        painter.pop_clip();
    }

private:
    std::unique_ptr<FileJob> preview_, choices_;
    int choice_index_{};
    size_t selected_{};
    std::shared_ptr<Button> all_{std::make_shared<Button>("Select all")};
    std::shared_ptr<Button> none_{std::make_shared<Button>("Clear all")};
    void mark_patch(bool selected) {
        if (preview_) {
            for (auto &f : preview_->fragments) f.selected = selected;
        } else if (job_ && job_->project_patch) {
            for (auto &f : job_->fragments)
                if (!f.mismatch && f.source == parts()[index_].source) f.selected = selected;
        }
        refresh();
    }
    std::string patch_status_;
    void nano_notice(const Inspection &disk) {
        job_->inspection = disk;
        patch_status_ = disk.change == DiskChange::Unchanged ?
            "Keep both opens nano in a new tab. F7 reviews disk changes." :
            "Disk changed. Merge updates only this buffer. Review disk separately with F7.";
    }
    int saved_index_{};
    const std::vector<ChangeFragment> &parts() const { return (preview_ ? preview_ : job_)->fragments; }
    void refresh() {
        if (preview_) {
            if (!choices_) {
                const auto &items = preview_->fragments;
                selected_ = std::count_if(items.begin(), items.end(), [](const auto &f) { return f.selected; });
                bool enabled = keep->is_enabled() && reload->is_enabled();
                bool marked = items[index_].selected;
                mark_->set_text(marked ? "Unmark" : "Mark");
                mark_->set_accent(marked);
                mark_->set_enabled(enabled);
                all_->set_enabled(enabled && selected_ < items.size());
                none_->set_enabled(enabled && selected_);
                patch->set_enabled(enabled && selected_);
            }
            update();
            return;
        }
        const auto &items = job_->fragments;
        if (job_->op == Operation::CompareDocument && !job_->nano_base) {
            pending_ = 0;
            auto count = std::count_if(items.begin(), items.end(), [](const auto &f) { return f.selected; });
            bool applicable = !items.empty() && !items[index_].mismatch;
            mark_->set_enabled(applicable);
            apply->set_enabled(job_->version_preview || applicable);
            if (job_->project_patch) {
                size_t marked = 0, available = 0, conflicts = 0;
                for (const auto &item : items) {
                    if (item.mismatch) ++conflicts;
                    else if (item.source == items[index_].source) {
                        ++available;
                        if (item.selected) ++marked;
                    }
                }
                all_->set_enabled(marked < available);
                none_->set_enabled(marked > 0);
                patch_status_ = msg_id("File ") + std::to_string(items[index_].source + 1) + "/" +
                    std::to_string(job_->project_patch->files.size()) + msg_id(" · selected: ") + std::to_string(marked) +
                    "/" + std::to_string(available) + msg_id(" · conflicts: ") + std::to_string(conflicts) +
                    msg_id(" · F3: hunk · Ctrl+F3: file");
            }
            bool marked = !items.empty() && items[index_].selected;
            mark_->set_text(marked ? "Unmark" : "Mark");
            mark_->set_accent(marked);
            group->set_text(msg_id("Apply marked (") + std::to_string(count) + ")");
            group->set_enabled(count > 0);
            update();
            return;
        }
        pending_ = std::count_if(items.begin(), items.end(), [](const ChangeFragment &f) {
            return f.resolution == Resolution::Pending;
        });
        auto choice = items.empty() ? Resolution::Automatic : items[index_].resolution;
        for (auto &button : {local_, disk_, both_})
            button->set_enabled(choice != Resolution::Automatic && job_->overwrite_blocked.empty() &&
                                (button != both_ || items[index_].source));
        local_->set_accent(choice == Resolution::Local);
        disk_->set_accent(choice == Resolution::Disk);
        both_->set_accent(choice == Resolution::Both);
        merge->set_enabled(!pending_ && job_->overwrite_blocked.empty());
        update();
    }
    std::string draft_status_;
    void remember() {
        if (!job_->review || !job_->overwrite_blocked.empty()) return;
        draft_status_ = "Saving draft…";
        auto next = std::make_shared<ConflictReview>(*job_->review);
        next->active = index_;
        next->parts[index_].choice = job_->fragments[index_].resolution;
        job_->review = next;
        checkpoint(std::move(next));
    }
    void choose(Resolution choice) {
        job_->fragments[index_].resolution = choice;
        remember();
        refresh();
    }
    void step(int delta) {
        int count = int(parts().size());
        if (!count) return;
        index_ = (index_ + count + delta) % count;
        if (!preview_) remember();
        first_ = offset_ = 0;
        refresh();
    }
    void scroll(int delta) { first_ = std::max(0, first_ + delta); update(); }
    std::shared_ptr<Button> previous_{std::make_shared<Button>("Previous")};
    std::shared_ptr<Button> mark_{std::make_shared<Button>("Mark")};
    std::shared_ptr<Button> next_{std::make_shared<Button>("Next")};
    std::shared_ptr<Button> local_{std::make_shared<Button>("Local")};
    std::shared_ptr<Button> disk_{std::make_shared<Button>("Disk")};
    std::shared_ptr<Button> both_{std::make_shared<Button>("Both (L+D)")};
    size_t pending_{0};
    std::unique_ptr<FileJob> job_;
    int index_{0}, first_{0}, offset_{0}, top_{0}, page_{1};
};

class RecentPanel final : public Widget {
public:
    RecentPanel() : Widget("RecentPanel") {
        add_child(list);
        add_child(workspaces);
        for (auto &button : {open, locate, forget, clear, back, restore, reset, history, switch_list, repair}) add_child(button);
        add_child(export_recent);
        add_child(export_panel);
        add_child(name_filter);
        add_child(date_filter);
        add_child(today);
        add_child(remove_version);
        name_filter->set_placeholder("Document name");
        date_filter->set_placeholder("YYYY-MM-DD[..YYYY-MM-DD]");
        for (auto field : {name_filter, date_filter}) {
            field->on_text_changed.connect([this](const std::string &) { filter_versions(); });
            field->on_return_pressed.connect([this](const std::string &) { list->set_focus(); });
        }
        today->on_click.connect([this]() {
            relative = !relative;
            today->set_accent(relative);
            date_filter->set_enabled(!relative);
            filter_versions();
        });
        list->on_selected.connect([this](int) { version_actions(); });
        set_visible(false);
    }

    const SavedVersion *version_at(int index) const {
        return versions && index >= 0 && size_t(index) < visible_versions.size() ? visible_versions[index] : nullptr;
    }

    void version_actions() {
        if (!versions || versions->damaged_archive) return;
        auto selected = version_at(list->selected());
        for (auto button : {open, forget, remove_version}) button->set_enabled(selected != nullptr);
        restore->set_enabled(selected && selected->restorable);
        clear->set_enabled(!relative && name_filter->text().empty() && date_filter->text().empty());
    }

    void filter_versions(bool tick = false) {
        if (!versions || versions->damaged_archive) return;
        const auto &clock = ArchiveClock::current();
        auto day = clock.format(time(nullptr)).substr(0, 10);
        if (tick && day == today_date && revision == clock.revision) return;
        today_date = day;
        revision = clock.revision;
        ArchiveFilter filter;
        filter.name = name_filter->text();
        bool valid = filter.parse(relative ? today_date : date_filter->text());
        bool account = versions->op == Operation::ListArchive;
        if (auto selected = version_at(list->selected())) anchor = selected;
        int next = -1;
        visible_versions.clear();
        std::vector<ListEntry> rows;
        for (const auto &v : versions->versions) {
            if (!valid) break;
            auto date = clock.format(v.archived);
            if (!filter.matches(v.path, date)) continue;
            if (anchor == &v) next = int(rows.size());
            visible_versions.push_back(&v);
            if (date.empty()) date = std::to_string(v.archived);
            auto path = display_path(v.path);
            auto info = "#" + std::to_string(v.record + 1) + " · " + v.format + " · " + std::to_string(v.bytes) + msg_id(" bytes");
            auto prefix = account ? "G" + std::to_string(v.chain) + " · " : std::string{};
            rows.push_back({prefix + date + " · " + path.substr(path.rfind('/') + 1), info + " · " + path, ":file"});
        }
        filter_status = clock.label + " · " + today_date + " · " + (!valid ? ui_text("Invalid day or range") :
            rows.empty() ? ui_text("No matching versions") : std::to_string(rows.size()) + " / " + std::to_string(versions->versions.size()));
        list->set_entries(std::move(rows));
        if (anchor) list->set_selected(next);
        version_actions();
        update();
    }

    void present(FileJob &job) {
        bool refresh = job.op == Operation::RefreshRecent;
        if (refresh && export_panel->is_visible()) return;
        if (refresh && job.recent_unchanged && job.error.empty() && readable) return;
        int selected = list->selected();
        auto selected_id = refresh && selected >= 0 && size_t(selected) < ids.size() ? ids[selected] : 0;
        std::string path;
        if (refresh && selected >= 0 && size_t(selected) < items.size()) path = items[selected].path;
        readable = job.error.empty();
        enabled = job.history_enabled;
        observed_at = job.requested_at;
        version = job.recent_version;
        history->set_enabled(readable);
        history->set_text(!readable ? "History unavailable" : enabled ? "Disable history…" : "Enable history");
        closed_mode = job.closed_mode;
        closed_tabs.clear();
        ids.clear();
        items.clear();
        if (readable) closed_tabs = std::move(job.closed);
        if (readable && closed_mode) {
            for (const auto &tab : closed_tabs) {
                const auto &v = tab.view;
                items.push_back({v.path, v.base.version, v.base.parent, v.base.hash, v.line, v.column});
                ids.push_back(tab.id);
            }
        } else if (readable) items = std::move(job.recent);
        std::vector<ListEntry> rows;
        for (const auto &item : items) {
            auto path = item.path;
            for (char &c : path) if (static_cast<unsigned char>(c) < 32) c = ' ';
            rows.push_back({path.substr(path.rfind('/') + 1) + "    " + std::to_string(item.line + 1) +
                            ":" + std::to_string(item.column + 1), path, ":file"});
        }
        if (refresh) {
            list->set_entries(std::move(rows), true);
            auto it = std::find_if(items.begin(), items.end(), [&](const auto &item) { return item.path == path; });
            auto row = std::find(ids.begin(), ids.end(), selected_id);
            if (closed_mode) list->set_selected(row == ids.end() ? -1 : int(row - ids.begin()));
            else list->set_selected(it == items.end() ? -1 : int(it - items.begin()));
            update();
        } else show_rows(std::move(rows), false);
        for (auto &button : {open, locate, forget, clear}) button->set_enabled(!items.empty());
        export_recent->set_enabled(!items.empty() && readable && enabled);
    }

    void show_rows(std::vector<ListEntry> rows, bool skipped, bool comparing = false,
                   std::shared_ptr<FileJob> archive = {}) {
        visible_versions.clear();
        anchor = nullptr;
        versions = std::move(archive);
        bool filtering = versions && !versions->damaged_archive;
        for (auto field : {name_filter, date_filter}) field->set_visible(filtering);
        today->set_visible(filtering);
        remove_version->set_visible(filtering);
        report = skipped;
        choosing = comparing;
        history->set_visible(!versions && !report && !choosing);
        workspaces->set_visible(history->is_visible());
        export_recent->set_visible(history->is_visible() && !closed_mode);
        switch_list->set_visible(history->is_visible());
        repair->set_visible(history->is_visible() || (report && !collection));
        switch_list->set_text(closed_mode ? "Recent documents" : "Closed tabs");
        locate->set_visible(history->is_visible());
        for (auto &button : {open, forget, clear, restore}) button->set_enabled(true);
        bool available = !versions || filtering;
        open->set_visible(!report && available);
        open->set_text(versions ? "Preview" : choosing ? "Compare" : "Open");
        forget->set_text(versions ? "Open copy" : "Remove (Del)");
        restore->set_text(versions ? "Restore to buffer…" : "Restore session");
        clear->set_text(versions ? (versions->damaged_archive ? "Reset archive" : "Clear versions") : "Clear all");
        bool account = versions && versions->op == Operation::ListArchive;
        forget->set_visible(!report && !choosing && available);
        restore->set_visible(!report && !choosing && available);
        clear->set_visible(!report && !choosing && (!account || versions->damaged_archive));
        reset->set_text(versions ? "Browse account archive" : "Clear saved session");
        reset->set_visible(!report && !choosing && !account && available);
        if (filtering) filter_versions();
        else list->set_entries(std::move(rows));
        set_visible(true);
        arrange(bounds());
        window()->set_focus_scope(this);
        list->set_focus();
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(10), row = ThemeManager::instance().control_height();
        int w = (width() - 5 * gap) / 4, x = gap;
        history->set_bounds({width() - gap - std::max(w, ui_px(170)), gap / 2, std::max(w, ui_px(170)), row});
        workspaces->set_bounds({history->bounds().x - gap - ui_px(155), gap / 2, ui_px(155), row});
        export_recent->set_bounds({workspaces->bounds().x - gap - ui_px(125), gap / 2, ui_px(125), row});
        export_panel->arrange({0, 0, width(), height()});
        int action = locate->is_visible() || remove_version->is_visible() ? (width() - 6 * gap) / 5 : w;
        for (auto &button : {open, locate, forget, remove_version, clear, back}) {
            if ((button == locate || button == remove_version) && !button->is_visible()) continue;
            button->set_bounds({x, height() - gap - row, action, row});
            x += action + gap;
        }
        int session_y = height() - 2 * (gap + row);
        int slot = repair->is_visible() ? w : 2 * w + gap;
        restore->set_bounds({gap, session_y, slot, row});
        reset->set_bounds({2 * gap + slot, session_y, slot, row});
        switch_list->set_bounds({3 * gap + 2 * slot, session_y, slot, row});
        repair->set_bounds({4 * gap + 3 * slot, session_y, slot, row});
        int top = gap + row;
        if (today->is_visible()) {
            int day_width = ui_px(94), field = (width() - 4 * gap - day_width) / 2;
            name_filter->set_bounds({gap, top, field, row});
            date_filter->set_bounds({2 * gap + field, top, field, row});
            today->set_bounds({width() - gap - day_width, top, day_width, row});
            top += 2 * row + gap;
        }
        list->set_bounds({gap, top, width() - 2 * gap, std::max(1, session_y - gap - top)});
    }

    std::optional<FileList> collection;
    std::shared_ptr<Button> export_recent{std::make_shared<Button>("Export…")};
    std::shared_ptr<RecentExportPanel> export_panel{std::make_shared<RecentExportPanel>()};
    bool report{};
    bool choosing{};
    bool readable{}, enabled{};
    bool closed_mode{};
    std::vector<unsigned long> ids;
    std::vector<ClosedTab> closed_tabs;
    std::shared_ptr<Button> switch_list{std::make_shared<Button>("Closed tabs")};
    unsigned long observed_at{};
    file_version_t version{};
    std::shared_ptr<Button> history{std::make_shared<Button>("Enable history")};
    std::shared_ptr<Button> workspaces{WorkspacePanel::button("Workspaces…")};
    std::shared_ptr<FileJob> versions;
    std::shared_ptr<TextBox> name_filter{std::make_shared<TextBox>()}, date_filter{std::make_shared<TextBox>()};
    std::shared_ptr<Button> today{std::make_shared<Button>("Today")}, remove_version{std::make_shared<Button>("Delete version…")};
    bool relative{};
    uint64_t revision{};
    std::string today_date, filter_status;
    // The archive snapshot owns these records and is immutable throughout review.
    std::vector<const SavedVersion *> visible_versions;
    const SavedVersion *anchor{};
    std::vector<unsigned long> sources;
    std::vector<RecentEntry> items;
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<Button> open{std::make_shared<Button>("Open")};
    std::shared_ptr<Button> locate{std::make_shared<Button>("Locate (F4)…")};
    std::shared_ptr<Button> forget{std::make_shared<Button>("Remove (Del)")};
    std::shared_ptr<Button> clear{std::make_shared<Button>("Clear all")};
    std::shared_ptr<Button> back{std::make_shared<Button>("Back (Esc)")};
    std::shared_ptr<Button> restore{std::make_shared<Button>("Restore session")};
    std::shared_ptr<Button> repair{std::make_shared<Button>("Repair paths…")};
    std::shared_ptr<Button> reset{std::make_shared<Button>("Clear saved session")};
protected:
    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, theme.surface());
        int right = export_recent->is_visible() ? export_recent->bounds().x : history->is_visible() ? workspaces->bounds().x : width();
        if (today->is_visible()) painter.draw_text({ui_px(10), list->bounds().y - today->height(), width() - ui_px(20), today->height()},
            filter_status, theme.default_font(), theme.text_primary());
        painter.draw_text({ui_px(10), 0, std::max(1, right - ui_px(20)), today->is_visible() ? today->bounds().y : list->bounds().y},
            tr(versions ? (versions->damaged_archive ? "Cannot read version archive — reset affects all documents" :
                         versions->op == Operation::ListArchive ? "Account archive — grouped by path and generation · Enter: preview" :
                         "Previous versions — newest first · Enter: compare with current buffer") :
            choosing ? "Compare active document with — choose a source (Enter)" :
            collection ? "File list — skipped entries below · Esc cancels opening" :
            report ? "Skipped documents — select the current versions again to open them" :
            !readable ? "Recent documents — cannot read profile" :
            !enabled ? "Recent documents — history is off" :
            closed_mode ? "Closed tabs — Enter: reopen · F4: locate file or folder · Shift+Del: clear" :
                     "Recent documents — Enter: open · Shift+Del: clear"), theme.default_font(), theme.text_primary());
    }
};

class CleanupPanel final : public Widget {
public:
    CleanupPanel() : Widget("CleanupPanel") {
        add_child(list_);
        for (auto &button : {scope_, trim_, blanks_, final_, previous_, next_, cancel, apply}) add_child(button);
        scope_->on_click.connect([this]() { options.selection = !options.selection; refresh(); });
        trim_->on_click.connect([this]() { options.trim = !options.trim; refresh(); });
        blanks_->on_click.connect([this]() { options.blanks = !options.blanks; refresh(); });
        final_->on_click.connect([this]() { options.final_break = !options.final_break; refresh(); });
        previous_->on_click.connect([this]() { if (first_) { first_ -= page; show_page(); } });
        next_->on_click.connect([this]() { if (first_ + page < plan.trims.size()) { first_ += page; show_page(); } });
        set_visible(false);
    }

    void present(TextArea::ViewState selection, size_t bytes) {
        size_ = bytes;
        view = selection;
        options = {};
        options.selection = view.anchor != view.cursor;
        scope_->set_enabled(options.selection);
        set_visible(true);
        window()->set_focus_scope(this);
        cancel->set_focus();
        refresh();
    }

    void preview(CleanupPreview result) {
        plan = std::move(result);
        scope_->set_text(options.selection ? "Scope: selection" : "Scope: document");
        auto toggle = [](Button &button, const char *label, bool enabled) {
            button.set_text(std::string(enabled ? "[x] " : "[ ] ") + msg_id(label));
            button.set_accent(enabled);
        };
        toggle(*trim_, "Trim spaces/tabs", options.trim);
        toggle(*blanks_, "Trim blank lines", options.blanks);
        toggle(*final_, "Add final EOL", options.final_break);
        apply->set_enabled(plan.count() && plan.error.empty());
        first_ = 0;
        show_page();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        const int gap = ui_px(10), row = ThemeManager::instance().control_height();
        const int w = (width() - 5 * gap) / 4;
        int x = gap;
        for (auto &button : {scope_, trim_, blanks_, final_}) {
            button->set_bounds({x, row + gap, w, row});
            x += w + gap;
        }
        x = gap;
        for (auto &button : {previous_, next_, cancel, apply}) {
            button->set_bounds({x, height() - gap - row, w, row});
            x += w + gap;
        }
        list_->set_bounds({gap, 2 * (row + gap), width() - 2 * gap, std::max(1, height() - 3 * row - 4 * gap)});
    }

    TextArea::ViewState view{};
    CleanupOptions options;
    CleanupPreview plan;
    Signal<> refresh;
    std::shared_ptr<Button> cancel{std::make_shared<Button>("Cancel (Esc)")};
    std::shared_ptr<Button> apply{std::make_shared<Button>("Apply")};

private:
    void show_page() {
        std::vector<ListEntry> rows;
        auto row = [&](std::string label) { rows.push_back({message_part(label), {}, {}}); };
        if (!plan.error.empty()) row(plan.error);
        if (options.selection && std::max(view.anchor, view.cursor) != size_) row("Selection excludes EOF — end-of-file options skipped.");
        else if (options.blanks) row("Only redundant empty lines at the end of the document are removed.");
        if (!plan.count()) row("No changes needed with these options.");
        if (plan.removed_lines) row(msg_id("EOF: remove empty lines: ") + std::to_string(plan.removed_lines));
        if (plan.added_break) row(msg_id("EOF: append ") + (plan.added_break == Buffer::lf ? "LF" : plan.added_break == Buffer::cr ? "CR" : "CRLF"));
        const size_t end = std::min(first_ + page, plan.trims.size());
        for (size_t i = first_; i < end; ++i) {
            auto t = plan.trims[i];
            row(msg_id("Line ") + std::to_string(t.line) + msg_id(" — remove trailing spaces: ") + std::to_string(t.spaces) +
                msg_id(", tabs: ") + std::to_string(t.tabs));
        }
        previous_->set_enabled(first_ != 0);
        next_->set_enabled(end < plan.trims.size());
        list_->set_entries(std::move(rows));
        update();
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, theme.surface());
        painter.draw_text({ui_px(10), 0, width() - ui_px(20), scope_->bounds().y},
            ui_text("Cleanup — changes: ") + std::to_string(plan.count()) + ui_text(" · Lines to trim: ") + std::to_string(plan.trims.size()) +
            ui_text(" · Save manually after applying"), theme.default_font(), theme.text_primary());
    }

    static constexpr size_t page = 128;
    size_t first_{}, size_{};
    std::shared_ptr<ListBox> list_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> scope_{std::make_shared<Button>()}, trim_{std::make_shared<Button>()},
        blanks_{std::make_shared<Button>()}, final_{std::make_shared<Button>()},
        previous_{std::make_shared<Button>("Previous")}, next_{std::make_shared<Button>("Next")};
};

class Editor;

class EditorWindow final : public SzpontUI::Window {
public:
    EditorWindow() : Window({ui_px(707), ui_px(492)}, std::string(tr("Text Editor"))) {}
    Editor *editor{nullptr};
    std::function<void()> review_disk;
    void focus_ready();
    bool closed{false};
protected:
    void on_focus_in(Event &event) override;
    void on_key_down(KeyEvent &event) override;
private:
    bool ready_reported_{false};
};

// Metadata only. The parallel queue in EditorTabs holds weak revision tokens,
// so reviewing a large window never pins buffers or old document baselines.
class SaveSelection final : public Widget {
public:
    SaveBatch::Results results;
    struct Row {
        std::string label;
        size_t cost;
        bool included{};
    };
    std::vector<Row> rows;
    std::shared_ptr<Button> apply{std::make_shared<Button>("Save batch")}, stop{std::make_shared<Button>("Stop")};
    SaveSelection() : Widget("SaveSelection") {
        add_child(list);
        for (auto b : {toggle, suggest, apply, stop}) add_child(b);
        toggle->on_click.connect([this]() { choose(list->selected()); });
        list->on_activated.connect([this](int i) { choose(i); });
        suggest->on_click.connect([this]() { propose(); });
        set_visible(false);
    }
    void propose() {
        SaveBatch::Allowance space;
        for (auto &row : rows) row.included = space.take(row.cost);
        if (!space.count && !rows.empty()) rows.front().included = true;
        refresh();
    }
    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int h = ThemeManager::instance().control_height(), gap = ui_px(5), w = (width() - 5 * gap) / 4;
        int y = height() - h - gap, x = gap;
        list->set_bounds({gap, 2 * h, width() - 2 * gap, std::max(1, y - 2 * h - gap)});
        for (auto b : {toggle, suggest, apply, stop}) {
            b->set_bounds({x, y, w, h});
            x += w + gap;
        }
    }
    void on_paint(Painter &p) override {
        auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        p.draw_text({ui_px(6), 0, width(), ThemeManager::instance().control_height()}, render(heading),
                    theme.default_font(), theme.text_primary());
        int h = ThemeManager::instance().control_height();
        p.draw_text({ui_px(6), h, width(), h}, render(results.summary()) + ui_text(" · Stop keeps remaining edits"),
                    theme.default_font(), theme.text_primary());
    }
private:
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<Button> toggle{std::make_shared<Button>("Include / exclude")}, suggest{std::make_shared<Button>("Suggest batch")};
    std::string heading;
    void choose(size_t i) {
        if (i >= rows.size()) return;
        auto &row = rows[i];
        if (!row.included) for (auto &other : rows)
            if (row.cost > SaveBatch::budget || other.cost > SaveBatch::budget) other.included = false;
        row.included = !row.included;
        refresh();
    }
    void refresh() {
        std::vector<ListEntry> entries;
        SaveBatch::Allowance space;
        bool single = false, fits = true;
        for (auto &row : rows) {
            bool large = row.cost > SaveBatch::budget;
            if (row.included) {
                if (large) single = true;
                else if (!space.take(row.cost)) fits = false;
            }
            std::string title = row.included ? "[x] " : "[ ] ";
            title += std::to_string(row.cost) + msg_id(" B recovery") + (large ? msg_id(" · Individual save only") : "");
            entries.push_back({title, row.label, ":file"});
        }
        heading = single ? msg_id("Save individually · Exceeds 32 MiB · Other tabs stay pending") :
                  !fits ? msg_id("Selection exceeds batch limit · Exclude tabs or suggest a batch") :
                  msg_id("Save All · ") + std::to_string(space.count) + msg_id(" of ") + std::to_string(rows.size()) +
                  msg_id(" pending · ") + std::to_string(space.remaining / 1024) + msg_id(" KiB free of 32 MiB");
        apply->set_text(single ? "Save individually" : "Save batch");
        apply->set_enabled(fits && (single || space.count));
        int i = list->selected();
        list->set_entries(std::move(entries), true);
        list->restore_selection(size_t(i) < rows.size() ? i : 0);
        list->set_focus();
        update();
    }
};

static void reap_dispatcher(pid_t pid);

static bool open_save_folder(const std::string &path) {
    if (path.empty() || path.front() != '/') return false;
    auto pid = fork();
    if (!pid) {
        execl("/usr/bin/szponter", "szponter", path.c_str(), (char *)nullptr);
        _exit(127);
    }
    if (pid > 0) reap_dispatcher(pid);
    return pid > 0;
}

static std::string save_folder(const std::string &path) {
    auto slash = path.rfind('/');
    return slash == std::string::npos ? "" : path.substr(0, slash ? slash : 1);
}

class BatchReview final : public Widget {
    using Choice = SaveBatch::Choice;
    using State = SaveBatch::State;
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<Button> toggle{std::make_shared<Button>("Resume / review")};
    std::shared_ptr<Button> guarded{std::make_shared<Button>("Recreate")};
    std::shared_ptr<Button> copy{std::make_shared<Button>("Save as copy…")};
    std::shared_ptr<Button> skip{std::make_shared<Button>("Skip")};
    std::shared_ptr<Button> folder{std::make_shared<Button>("Rescue to folder…")};
    std::shared_ptr<Button> browse{std::make_shared<Button>("Open folder")};
    std::shared_ptr<TextBox> name{std::make_shared<TextBox>()};
    std::shared_ptr<FilePicker> picker;
    bool editing{};

    SaveBatch::Entry *current() {
        if (busy || !rescuing || !plan || size_t(selected()) >= plan->entries.size()) return nullptr;
        auto &e = plan->entries[selected()];
        return e.record.saved || e.record.skipped || (!e.draft && (!live || e.image.empty())) ? nullptr : &e;
    }
    void load_name() {
        if (!rescuing || busy) return;
        auto *e = current();
        editing = true;
        name->set_enabled(e != nullptr);
        name->set_text(e ? e->copy_name : "");
        editing = false;
    }
    void dirty() {
        plan->ready_to_copy = false;
        message = "Recheck names and space before publishing";
        apply->set_text("Check plan");
        update();
    }

    void update_guarded() {
        if (!plan || busy) return;
        const auto i = size_t(selected());
        const auto *e = i < plan->entries.size() ? &plan->entries[i] : nullptr;
        guarded->set_text(e && e->can_split ? "Split this name" : "Recreate");
        guarded->set_enabled(e && (e->can_recreate || e->can_split) && e->draft && (!live || e->base));
        update();
    }

    void choose(Choice choice) {
        if (picking()) return;
        if (rescuing) {
            if (choice == Choice::Copy) return pick_folder();
            if (auto *e = current()) {
                e->included = !e->included;
                dirty();
                refresh();
            }
            return;
        }
        if (plan->rescue_only) return pick_folder();
        int i = list->selected();
        if (i < 0 || size_t(i) >= plan->entries.size()) return;
        auto &e = plan->entries[i];
        if (!e.draft || picking()) return;
        if (choice == Choice::Recreate && !e.can_recreate) return;
        if (choice == Choice::Split && !e.can_split) return;
        if (live) {
            if (!e.base || e.choice == Choice::Keep || e.choice == Choice::Review) return;
            if (choice == Choice::Copy || (choice == Choice::Resume && e.base->path.empty() && !e.base->unresolved)) {
                if (!e.output_bytes) {
                    if (e.problem.empty()) e.problem = "Recheck the draft before choosing a destination.";
                    return refresh();
                }
                picker = std::make_shared<FilePicker>(choice == Choice::Copy ? "Choose a new copy name" : "Name document",
                                                      true, "", window);
                picker->set_save_requirements({e.output_bytes});
                picker->on_save().connect([this, i, choice, expected = std::weak_ptr(plan), revision = e.record.revision,
                                           base = std::weak_ptr(e.base)](const FilePicker::SaveTarget &target) {
                    if (!plan || expected.lock() != plan || busy || !live || rescuing || size_t(i) >= plan->entries.size()) return;
                    auto &entry = plan->entries[i];
                    if (!entry.base || entry.base != base.lock() || entry.record.revision != revision || !entry.draft) return;
                    entry.selection = target;
                    entry.choice = choice;
                    entry.problem = target.version ? "Choose a new, unused filename." : "Recheck new destination";
                    refresh();
                });
                return picker->show();
            }
            e.choice = choice;
            e.selection.reset();
            e.problem = choice == Choice::Resume ? "Recheck original" : "";
            return refresh();
        }
        if (choice == Choice::Resume && e.state != State::Pending) choice = Choice::Review;
        e.choice = choice;
        refresh();
    }
public:
    bool live{}, rescuing{}, busy{}, attempted{};
    std::string message;
    Signal<Operation, bool, std::optional<FilePicker::SaveTarget>, size_t> check;
    void pick_folder() {
        if (picking() || !plan || plan->portable) return;
        if (!rescuing) for (auto &e : plan->entries)
            e.included = !e.record.saved && !e.record.skipped && ((live && !e.image.empty()) || e.draft) &&
                         (!live || !e.base || e.choice != Choice::Skip);
        rescuing = true;
        plan->ready_to_copy = false;
        plan->capacity.clear();
        refresh();
        check.emit(Operation::MeasureRescue, false, {}, 0);
    }
    void pick_first_copy(const FileJob &job) {
        message = "Choose a new name for the first copy or adjust the selection.";
        refresh();
        // Directory-only mode bypasses FilePicker's save preflight. Bind the
        // folder to a real output and review all names before publication.
        auto initial = plan->rescue_folder;
        if (!initial.empty() && initial.back() != '/') initial += '/';
        picker = std::make_shared<FilePicker>("Rescue independent copies to a folder", true, initial + job.path, window);
        picker->set_save_requirements({job.output_bytes, job.workspace_bytes});
        picker->on_save().connect([this, expected = std::weak_ptr(plan), i = job.batch_index](const FilePicker::SaveTarget &target) {
            if (!plan || plan != expected.lock() || busy || !rescuing) return;
            if (target.version) {
                message = "Choose an unused filename. No file replaced.";
                return update();
            }
            plan->rescue_folder = save_folder(target.path);
            plan->rescue_parent = target.parent;
            check.emit(Operation::CheckRescue, true, target, i);
        });
        picker->show();
    }
    EditorWindow *window{};
    bool picking() const { return busy || (picker && picker->is_visible()); }
    int selected() const { return list->selected(); }
    std::shared_ptr<Button> compare{std::make_shared<Button>("Compare")};
    std::shared_ptr<Button> cancel{std::make_shared<Button>("Cancel")};
    std::shared_ptr<SaveBatch> plan;
    std::shared_ptr<Button> apply{std::make_shared<Button>("Apply choices")};
    BatchReview() : Widget("BatchReview") {
        add_child(list);
        add_child(folder);
        add_child(browse);
        add_child(guarded);
        guarded->on_click.connect([this]() {
            if (picking() || !plan || size_t(selected()) >= plan->entries.size()) return;
            choose(plan->entries[selected()].can_split ? Choice::Split : Choice::Recreate);
        });
        browse->on_click.connect([this]() {
            if (picking() || !plan || size_t(selected()) >= plan->entries.size()) return;
            if (plan->rescue_only && plan->issue.volume.filesystem) {
                if (plan->issue.attached_folder()) open_save_folder(plan->issue.directory);
                return;
            }
            auto &e = plan->entries[selected()];
            auto path = e.selection ? e.selection->path : e.base && e.base->unresolved ? e.base->unresolved->target.path :
                        e.destination.empty() ? e.path : e.destination;
            open_save_folder(save_folder(path));
        });
        add_child(name);
        folder->on_click.connect([this]() { pick_folder(); });
        list->on_selected.connect([this](int) { load_name(); update_guarded(); });
        name->on_text_changed.connect([this](const std::string &text) {
            if (editing) return;
            if (auto *e = current()) {
                e->copy_name = text;
                e->copy_problem.clear();
                e->included = true;
                dirty();
            }
        });
        name->on_return_pressed.connect([this](const std::string &) {
            if (picking()) return;
            if (plan->rescue_folder.empty()) return pick_folder();
            check.emit(Operation::CheckRescue, false, {}, 0);
        });
        for (auto b : {toggle, copy, skip, apply, compare, cancel}) add_child(b);
        toggle->on_click.connect([this]() { choose(Choice::Resume); });
        copy->on_click.connect([this]() { choose(Choice::Copy); });
        skip->on_click.connect([this]() { choose(live ? Choice::Skip : Choice::Keep); });
        list->on_activated.connect([this](int) { choose(Choice::Resume); });
        set_visible(false);
    }
    void refresh(bool first_problem = false) {
        const bool only = plan->rescue_only && !rescuing;
        toggle->set_visible(!only);
        copy->set_visible(!only && !(rescuing && plan->portable));
        apply->set_visible(!only || (live && plan->issue.exhausted() && !plan->portable));
        folder->set_visible(!rescuing);
        browse->set_visible(!rescuing);
        guarded->set_visible(!rescuing && !only);
        name->set_visible(rescuing);
        skip->set_visible(!rescuing && !only);
        compare->set_visible(!rescuing && !only);
        copy->set_text(rescuing ? "Change folder…" : "Save as copy…");
        cancel->set_text(rescuing && attempted ? "Done" : "Cancel");
        compare->set_text(live ? "Compare" : "Decide later");
        skip->set_text(live ? "Skip" : "Keep in tab");
        cancel->set_visible(true);
        toggle->set_text(live ? "Original / Name…" : "Resume / review");
        apply->set_text(only ? "Retry queue" : live ? "Recheck & save" : "Apply choices");
        if (rescuing) {
            toggle->set_text("Include / exclude");
            apply->set_text(plan->ready_to_copy ? "Publish copies" : "Check plan");
        }
        std::vector<ListEntry> rows;
        for (auto &e : plan->entries) {
            if (rescuing) {
                std::string title = e.record.saved ? msg_id("Saved") : e.record.skipped ? msg_id("Skipped") : !e.included ? msg_id("Excluded") :
                                    e.copy_problem.empty() ? msg_id("Copy") : message_part(e.copy_problem);
                std::string source = e.path.empty() ? msg_id("Untitled #") + std::to_string(rows.size() + 1) : display_path(e.path);
                std::string target = e.record.saved ? e.destination : e.copy_name;
                rows.push_back({title + " · " + display_path(target), "r" + std::to_string(e.record.revision) + " · " +
                                encoding_name(Encoding(e.record.encoding)) + " · " + source, ":file"});
                continue;
            }
            if (live && e.base && e.choice != Choice::Keep && e.choice != Choice::Review) {
                std::string name = e.base->path.empty() ? msg_id("Untitled #") + std::to_string(rows.size() + 1) : display_path(e.base->path);
                if (e.base->path.empty() && !e.selection) {
                    std::string_view text = e.draft->buffer.text;
                    size_t end = std::min<size_t>(80, text.size());
                    while (end && end < text.size() && Utf8::continuation(text[end])) --end;
                    if (end) name += " · " + display_path(text.substr(0, end));
                }
                if (e.selection) name += " → " + display_path(e.selection->path);
                std::string status = e.choice == Choice::Skip ? msg_id("Skip (keep draft)") : !e.problem.empty() ? message_part(e.problem) :
                                     e.choice == Choice::Recreate ? msg_id("Recreate only if still missing") :
                                     e.choice == Choice::Split ? msg_id("Split this name · other names keep disk contents") :
                                     e.choice == Choice::Copy ? msg_id("Ready to copy") : msg_id("Ready to save");
                if (e.record.target.links > 1 || e.recheck) status = msg_id("Names: ") +
                    std::to_string(e.record.target.links) + " · " + status;
                rows.push_back({status, name, ":file"});
                continue;
            }
            std::string title = e.state == State::Saved ? (e.splitting ? msg_id("Split saved") : e.recreation ? msg_id("Recreated") : msg_id("Saved")) :
                e.can_split ? msg_id("Linked file") :
                e.can_recreate ? msg_id("Deleted · confirm Recreate") : e.state == State::Pending ? msg_id("Pending") :
                e.state == State::Changed ? msg_id("Changed") : e.state == State::Skipped ? msg_id("Skipped") : msg_id("Unavailable");
            if (e.draft) title += e.choice == Choice::Resume ? msg_id(" → Resume") : e.choice == Choice::Copy ? msg_id(" → Save copy") :
                e.choice == Choice::Recreate ? msg_id(" → Recreate") :
                e.choice == Choice::Split ? msg_id(" → Split this name only") :
                e.choice == Choice::Review ? msg_id(" → Open for review") : e.choice == Choice::Keep ? msg_id(" → Keep in tab") : msg_id(" → Decide later");
            if (e.record.target.links > 1 || e.recheck) title = msg_id("Names: ") +
                std::to_string(e.record.target.links) + " · " + title;
            title += " · r" + std::to_string(e.record.revision) + " · " + encoding_name(Encoding(e.record.encoding));
            title += e.record.ending == Buffer::crlf ? " · CRLF" : e.record.ending == Buffer::cr ? " · CR" : " · LF";
            std::string label = e.path.empty() ? msg_id("Untitled") : display_path(e.path);
            if (!e.destination.empty() && e.destination != e.path) label += " → " + display_path(e.destination);
            rows.push_back({title, label, ":file"});
        }
        int i = list->selected();
        list->set_entries(std::move(rows), true);
        if (first_problem) {
            auto first = std::find_if(plan->entries.begin(), plan->entries.end(), [](auto &e) { return !e.problem.empty(); });
            list->set_selected(first - plan->entries.begin());
        } else list->restore_selection(i < 0 || size_t(i) >= plan->entries.size() ? 0 : i);
        update_guarded();
        list->set_focus();
        load_name();
        arrange(bounds());
        update();
    }
    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int row = ThemeManager::instance().control_height(), gap = ui_px(6), cols = 3;
        int w = (width() - (cols + 1) * gap) / cols;
        int y = height() - 3 * (gap + row);
        int top = rescuing ? 3 * row : row;
        list->set_bounds({gap, top, width() - 2 * gap, std::max(1, y - top - gap)});
        browse->set_bounds({gap, y, w, row});
        folder->set_bounds({2 * gap + w, y, guarded->is_visible() ? w : width() - 3 * gap - w, row});
        guarded->set_bounds({3 * gap + 2 * w, y, w, row});
        name->set_bounds({gap, y, width() - 2 * gap, row});
        y += gap + row;
        int x = gap;
        for (auto b : {toggle, copy, skip, apply, compare, cancel}) {
            if (b == apply) { x = gap; y += gap + row; }
            if (!b->is_visible()) continue;
            b->set_bounds({x, y, w, row});
            x += w + gap;
        }
    }
    void on_paint(Painter &p) override {
        auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        if (busy || rescuing) {
            int h = ThemeManager::instance().control_height();
            p.draw_text({ui_px(6), 0, width(), h}, render(message), theme.default_font(), theme.text_primary());
            if (!busy) {
                p.draw_text({ui_px(6), h, width(), h}, display_path(plan->rescue_folder), theme.default_font(), theme.text_primary());
                p.draw_text({ui_px(6), 2*h, width(), h}, render(plan->capacity), theme.default_font(), theme.text_primary());
            }
            return;
        }
        const bool linked = size_t(selected()) < plan->entries.size() && plan->entries[selected()].can_split;
        p.draw_text({ui_px(6), 0, width(), ThemeManager::instance().control_height()},
                    plan->rescue_only ? ui_text("Recovery unavailable · Rescue journal in destination · Ctrl+Alt+R to reopen") :
                    linked ? tr("Split changes only this name. Other names keep the old contents and need fresh approval.") :
                    plan->committed && live ? tr("Queue paused · Review the remaining names before saving.") :
                    live ? ui_text("Save check · No files written · Compare leaves the queue · Esc cancels") :
                           ui_text("Interrupted save · Choose an action per document · Changed files require review (F7) or a copy"),
                    theme.default_font(), theme.text_primary());
    }
};

struct FormatScan final : SearchTask {
    struct Row {
        unsigned long owner{}, generation{}, revision{}, watch{};
        std::shared_ptr<const Document> base;
        std::string label, formats, problem;
        bool included{true};
    };
    struct Input {
        size_t index;
        Row row;
        Buffer snapshot;
    };
    std::vector<Input> inputs;
    std::optional<Encoding> encoding;
    char ending{};

    static std::string describe(const Buffer &b) {
        auto label = b.format();
        if (b.encoding == Encoding::Utf16LE || b.encoding == Encoding::Utf16BE) label += " +BOM";
        else if (b.encoding == Encoding::Utf8) label += " −BOM";
        return label;
    }
    void run() override {
        for (auto &[index, row, snapshot] : inputs) {
            if (!row.problem.empty()) continue;
            Buffer target = snapshot;
            target.convert_format(encoding.value_or(snapshot.encoding), ending);
            row.formats = describe(snapshot) + " → " + describe(target);
            std::string bytes;
            if (!target.serialize(bytes, row.problem, nullptr, false, true)) continue;
            Buffer decoded;
            if (!decoded.decode(bytes, target.encoding) || decoded.text != snapshot.text) {
                row.problem = "Conversion would change the text.";
                continue;
            }
            row.formats += " · " + std::to_string(bytes.size()) + " B";
            if (row.base->inspect().change != DiskChange::Unchanged)
                row.problem = "Disk changed. Review with Ctrl+F7.";
        }
    }
};

class FormatReview final : public Widget {
public:
    std::vector<FormatScan::Row> rows;
    std::shared_ptr<FormatScan> pending;
    std::optional<Encoding> encoding{Encoding::Utf8};
    char ending{};
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<Button> charset{std::make_shared<Button>()}, lines{std::make_shared<Button>()},
        check{std::make_shared<Button>("Recheck")}, all{std::make_shared<Button>("All / none")},
        toggle{std::make_shared<Button>("Include / exclude")},
        apply{std::make_shared<Button>("Apply to buffers")}, save{std::make_shared<Button>("Apply and save")},
        cancel{std::make_shared<Button>("Cancel")};

    FormatReview() : Widget("FormatReview") {
        add_child(list);
        for (auto b : {charset, lines, check, all, toggle, apply, save, cancel}) add_child(b);
        all->on_click.connect([this]() {
            bool select = std::none_of(rows.begin(), rows.end(), [](const auto &r) { return r.included; });
            for (auto &row : rows) row.included = select;
            refresh();
        });
        list->on_activated.connect([this](int i) { choose(i); });
        toggle->on_click.connect([this]() { choose(list->selected()); });
        set_visible(false);
    }
    void choose(size_t i) {
        if (pending || i >= rows.size() || !rows[i].problem.empty()) return;
        rows[i].included = !rows[i].included;
        refresh();
    }
    void refresh() {
        charset->set_text(encoding ? encoding_name(*encoding) : "Keep encoding");
        lines->set_text(!ending ? "Keep endings" : ending == Buffer::lf ? "LF" : ending == Buffer::cr ? "CR" : "CRLF");
        std::vector<ListEntry> entries;
        size_t count = 0;
        for (auto &r : rows) {
            bool blocked = !r.problem.empty();
            if (!blocked && r.included) ++count;
            std::string title = blocked ? "[!] " : r.included ? "[x] " : "[ ] ";
            title += blocked ? message_part(r.problem) + " · " + r.label : r.label;
            entries.push_back({title, r.formats, ":file"});
        }
        for (auto b : {charset, lines, toggle, check, all}) b->set_enabled(!pending);
        check->set_text(pending ? "Checking…" : "Recheck");
        apply->set_enabled(!pending && count);
        save->set_enabled(!pending && count);
        int i = list->selected();
        list->set_entries(std::move(entries), true);
        if (!rows.empty()) list->restore_selection(size_t(i) < rows.size() ? i : 0);
        list->set_focus();
        update();
    }
    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(5), h = ThemeManager::instance().control_height();
        int x = gap, y = height() - h - gap;
        for (auto b : {charset, lines, check, all}) {
            int w = (width() - gap * 5) / 4;
            b->set_bounds({x, gap, w, h});
            x += w + gap;
        }
        list->set_bounds({gap, h + 2 * gap, width() - 2 * gap, std::max(1, y - h - 3 * gap)});
        x = gap;
        for (auto b : {toggle, apply, save, cancel}) {
            int w = (width() - gap * 5) / 4;
            b->set_bounds({x, y, w, h});
            x += w + gap;
        }
    }
    void on_paint(Painter &p) override {
        p.fill_rect({0, 0, width(), height()}, current_theme().surface());
    }
};

class DiskReview final : public Widget {
public:
    enum Action { Skip, Reload, Keep, Compare, Merge, Copy, Recreate };
    struct Row {
        unsigned long owner, generation, revision, watch;
        std::shared_ptr<const Document> base;
        Inspection disk;
        bool dirty, kept;
        Action action{Skip};
        std::optional<FilePicker::SaveTarget> target{};
        std::optional<uint64_t> approved_bytes{};
        bool matches(const Row &other) const {
            return owner == other.owner && generation == other.generation && revision == other.revision &&
                   watch == other.watch && base == other.base && disk == other.disk && dirty == other.dirty;
        }
        bool allows(Action a) const {
            if (a == Skip) return true;
            if (base->preview || disk.change == DiskChange::Unchanged) return false;
            if (a == Copy) return true;
            if (base->unresolved || base->sync_pending) return false;
            if (a == Recreate) return base->can_recreate(disk);
            if (a == Keep) return true;
            if (!disk.version.filesystem) return false;
            return a != Reload || (!dirty && (disk.change == DiskChange::Contents || disk.change == DiskChange::Metadata));
        }
    };
    std::vector<Row> rows;
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<Button> apply{std::make_shared<Button>("Apply choices")}, cancel{std::make_shared<Button>("Cancel")};
    std::shared_ptr<FilePicker> picker;
    Signal<size_t> measure_copy;
    bool picking() const { return measuring || (picker && picker->is_visible()); }
    std::optional<std::pair<size_t, Row>> measuring;

    void pick_copy(size_t i, size_t bytes) {
        picker = std::make_shared<FilePicker>("Save independent copy under a new name", true, "", window());
        picker->set_save_requirements({bytes});
        picker->on_save().connect([this, i, bytes, expected = rows[i]](const FilePicker::SaveTarget &target) {
            if (i >= rows.size() || !rows[i].matches(expected)) return;
            rows[i].target = target;
            rows[i].approved_bytes = bytes;
            rows[i].action = Copy;
            refresh();
        });
        picker->show();
    }

    DiskReview() : Widget("DiskReview") {
        add_child(list);
        for (auto a : {Reload, Keep, Compare, Merge, Copy, Recreate, Skip}) {
            auto button = std::make_shared<Button>(label(a));
            add_child(button);
            buttons.push_back(button);
            button->on_click.connect([this, a]() { choose(a); });
        }
        add_child(apply);
        add_child(cancel);
        list->on_selected.connect([this](int i) { controls(i); });
        set_visible(false);
    }
    void refresh() {
        int i = list->selected();
        std::vector<ListEntry> entries;
        bool any = false;
        for (auto &r : rows) {
            std::string title = r.base->preview ? msg_id("Preview") : r.base->unresolved ? msg_id("Save pending") :
                                r.dirty ? msg_id("Modified") : msg_id("Clean");
            title += " · ";
            switch (r.disk.change) {
            case DiskChange::Unchanged: title += msg_id("Unchanged"); break;
            case DiskChange::Contents: title += msg_id("Contents changed"); break;
            case DiskChange::Metadata: title += msg_id("Metadata changed"); break;
            case DiskChange::Replaced: title += msg_id("Replaced"); break;
            case DiskChange::Deleted: title += msg_id("Deleted or moved"); break;
            case DiskChange::Folder: title += msg_id("Folder changed"); break;
            case DiskChange::Unavailable: title += msg_id("Unavailable"); break;
            }
            if (r.kept) title += msg_id(" · Local kept");
            if (r.action != Skip) { title += " → "; title += msg_id(label(r.action)); any = true; }
            auto path = display_path(r.base->path);
            if (r.target) path += " → " + display_path(r.target->path);
            entries.push_back({title, path, ":file"});
        }
        apply->set_enabled(any);
        list->set_entries(std::move(entries), true);
        if (i < 0 || size_t(i) >= rows.size()) i = 0;
        if (!rows.empty()) list->restore_selection(i);
        controls(i);
        update();
    }
    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int h = ThemeManager::instance().control_height(), gap = ui_px(5);
        int y = height() - 2 * (h + gap);
        list->set_bounds({gap, h, width() - 2 * gap, std::max(1, y - h - gap)});
        for (int i = 0; i < 9; ++i) {
            auto b = i == 8 ? cancel : i == 7 ? apply : buttons[i];
            int columns = i < 5 ? 5 : 4, w = (width() - gap) / columns - gap;
            b->set_bounds({gap + i % 5 * (w + gap), y + i / 5 * (h + gap), w, h});
        }
    }
    void on_paint(Painter &p) override {
        auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        p.draw_text({ui_px(6), 0, width(), ThemeManager::instance().control_height()},
                    rows.empty() ? ui_text("Disk changes · No named documents") :
                    ui_text("Disk changes · Reload clean files only · Merge non-overlapping edits, review conflicts"),
                    theme.default_font(), theme.text_primary());
    }
private:
    std::vector<std::shared_ptr<Button>> buttons;
    static const char *label(Action a) {
        static constexpr const char *names[] = {"Skip", "Reload", "Keep local", "Compare", "Merge", "Save copy…", "Recreate"};
        return names[a];
    }
    void controls(int i) {
        for (size_t n = 0; n < buttons.size(); ++n)
            buttons[n]->set_enabled(size_t(i) < rows.size() && rows[i].allows(Action((n + 1) % buttons.size())));
    }
    void choose(Action a) {
        size_t i = list->selected();
        if (picking() || i >= rows.size() || !rows[i].allows(a)) return;
        auto &r = rows[i];
        if (a == Copy) return measure_copy.emit(i);
        r.action = a;
        r.target.reset();
        refresh();
    }
};

class EditorTabs final : public Widget {
public:
    EditorTabs(EditorWindow &window, BufferHistory::Budget &buffer_budget);
    bool ready() const { return io_.fd() >= 0; }
    void shutdown();
    void translate(bool language_changed);
    void add(std::optional<Buffer> fragment = {}, bool recovered = false, std::shared_ptr<RecoveryStore> nano = {});
    enum class Launcher { Nano, Calc };
    void track_launcher(pid_t pid, unsigned long owner, Launcher app);
    void reveal_active();
    void choose_source(Editor &target);
    void search_tabs(Editor &editor, bool preview);
    void replace_group(TabSearch *plan, bool redo, const FileJob *patch = nullptr);
    void project_patch(Editor &editor, std::unique_ptr<FileJob> job);
    void bookmarks(int direction, bool append = false);
    void positions_saved(unsigned long owner, const FileJob &job, const std::shared_ptr<const Document> &document);
    void toggle_bookmark();
    Editor *source(unsigned long id) const;
    void invalidate_source(unsigned long id);
    void link_split(unsigned long id, const Destination &original);
    const EditorPreferences &preferences() const { return preferences_; }
    void save_preferences(EditorPreferences value, bool reset = false);
    void submit_profile(std::unique_ptr<FileJob> job);
    void export_history(Editor &owner, std::optional<FilePicker::SaveTarget> target = {}, uint64_t bytes = 0);
    bool history_blocked() const { return !history_queue_.jobs.empty() && !history_queue_.jobs.front()->error.empty(); }
    void review_profile(bool closing = false);
    void drain_profile(Editor &editor);
    bool autosave_ready() const {
        return !saving_preferences_ && batch_ == Batch::Idle && !restoring_ && !blocked();
    }
    bool shortcut(XKeyEvent key);
    void open(const std::string &path, Position position = {});
    void open_recent(FileJob &checked);
    void reopen_last(unsigned long id = 0);
    const SessionTab *recent_view(const RecentEntry &item) const;
    void open_selected(const std::vector<FilePicker::OpenFile> &files, Position position = {},
                       std::vector<std::vector<Position>> positions = {}, FileList::Project project = {}, bool reuse = false);
    void open_comparison(const FilePicker::OpenFile &target, const FilePicker::OpenFile &source);
    void review_collection(FileList selection);
    bool collecting() const { return collection_->is_visible(); }
    bool reviewing_clipboard() const { return clipboard_->is_visible(); }
    void scan();
    void restore(bool startup = false, bool explicit_files = false);
    void repair_paths();
    void repair_closed(const std::vector<ClosedTab> &tabs, int selected, unsigned long observed);
    void locate_folder(Editor &editor);
    bool repairing() const { return repair_->is_visible(); }
    bool managing_workspaces() const { return spaces_->is_visible(); }
    void show_workspaces();
    void restore_marks(Editor &editor, const RecentEntry *source = nullptr, const SessionTab *closed = nullptr);
    void clear_session();
    void checkpoint(unsigned long selected = 0);
    int watch_parent(const std::string &path, bool direct);
    void release_watch(int wd);
    bool drain_events();
    Editor &destination();
    void approve(Editor &editor);
    void closed(Editor &editor);
    void closing_tab(unsigned long owner);
    bool bind_save(FileJob &job);
    bool resume_space(FileJob &job);
    void retry_manifest();
    bool reviewing_batch() const { return batch_review_->is_visible() || selection_->is_visible(); }
    bool reviewing_disk() const { return disk_->is_visible(); }
    bool reviewing_formats() const { return formats_->is_visible(); }
    void show_formats();
    void show_disk();
    void refresh_disk();
    void save_result(const FileJob &job);
    void autosave_result(const FileJob &job, const std::shared_ptr<const Document> &successor);
    void arrange(Rect bounds) override;
    DocumentIO io_;
private:
    using WorkspaceAction = WorkspaceTask::Action;
    std::shared_ptr<WorkspacePanel> spaces_{std::make_shared<WorkspacePanel>()};
    void workspace_action(WorkspaceAction action, bool confirmed = false);
    void finish_workspace(WorkspaceTask &task);
    void hide_workspaces();
    bool can_replace_workspace() const;
    std::shared_ptr<Button> disk_button_{std::make_shared<Button>("Disk (Ctrl+F7)")};
    std::shared_ptr<DiskReview> disk_{std::make_shared<DiskReview>()};
    std::deque<DiskReview::Row> comparisons_;
    DiskReview::Row disk_row(const Editor &tab) const;
    void finish_disk(bool apply);
    std::shared_ptr<Button> clipboard_button_{std::make_shared<Button>("Open clipboard…")};
    std::shared_ptr<ClipboardPanel> clipboard_{std::make_shared<ClipboardPanel>()};
    std::shared_ptr<ClipboardScan> clipboard_scan_;
    bool ready_for_file_list();
    void open_clipboard();
    void finish_clipboard(ClipboardScan &scan);
    void close_clipboard(bool accept);
    bool activate_clipboard(const FilePicker::OpenFile &file);
    std::shared_ptr<Button> export_tabs_{std::make_shared<Button>("Collections…")};
    std::shared_ptr<CollectionPanel> collection_{std::make_shared<CollectionPanel>()};
    bool collection_saves_{};
    void show_collection();
    void hide_collection();
    void cancel_collection();
    void check_collection();
    void submit_collection(std::optional<FilePicker::SaveTarget> target = {}, uint64_t approved = 0);
    void finish_collection(FileJob &job);
    void reveal_tabs(const std::vector<unsigned long> &ids, bool overview);
    void launch_reveal(FileJob &job);
    void finish_reveal(std::string message, bool error);
    std::unique_ptr<RevealRequest> reveal_;
    bool reveal_overview_{};
    pid_t reveal_pid_{};
    TimerId reveal_timer_{};
    void pick_collection(bool save);
    void pick_import();
    void scan_import(bool accepting, bool expand = false);
    std::vector<std::string> import_stream_;
    struct RetryImport {
        FileList::File source;
        std::vector<std::string> stream;
        std::string base;
        file_version_t parent;
        std::map<std::string, std::string> attempted;
    } retry_import_;
    bool retrying_import_{};
    void finish_import(CollectionScan &scan);
    void save_collection();
    void start_saves();
    void submit_search(std::shared_ptr<TabSearch> plan);
    void finish_search(std::shared_ptr<TabSearch> plan);
    void show_results(bool visible);
    void visit_result(int index);
    void toggle_result();
    void export_positions();
    void refresh_results();
    std::shared_ptr<TabSearch> results_;
    bool searching_{};
    uint64_t replacement_serial_{};
    std::vector<unsigned long> replacement_tabs_;
    std::shared_ptr<ListBox> matches_{std::make_shared<ListBox>()};
    std::shared_ptr<Button> visit_{std::make_shared<Button>("Go to hit")};
    std::shared_ptr<Button> toggle_{std::make_shared<Button>("Toggle row")};
    std::shared_ptr<Button> include_marks_{std::make_shared<Button>("+ Bookmarks")};
    std::shared_ptr<Button> export_positions_{std::make_shared<Button>("Positions0…")};
    std::shared_ptr<Button> apply_{std::make_shared<Button>("Apply marked")};
    std::shared_ptr<Button> dismiss_{std::make_shared<Button>("Dismiss")};
    EditorPreferences preferences_;
    bool saving_preferences_{};
    struct ProfileQueue {
        bool active{};
        std::deque<std::unique_ptr<FileJob>> jobs;
    } defaults_queue_, history_queue_, archive_queue_, session_queue_;
    ProfileQueue &profile_queue(const FileJob &job);
    void advance_profile(ProfileQueue &queue);
    void finish_profile(std::unique_ptr<FileJob> job);
    unsigned long waiting_profile_{};
    void loaded(FileJob &job);
    void advance_restore();
    void finish_repair(bool apply);
    std::unique_ptr<FileJob> session_snapshot(unsigned long selected);
    std::shared_ptr<RelocationPanel> repair_{std::make_shared<RelocationPanel>()};
    std::deque<Relocation> approved_moves_;
    bool relocating_{}, missing_views_{};
    std::shared_ptr<SessionStore> session_{std::make_shared<SessionStore>()};
    unsigned long restored_active_{}, window_active_{};
    std::vector<SessionTab> layout_;
    std::vector<std::pair<size_t, SessionTab>> skipped_views_;
    std::deque<SessionTab> archived_marks_;
    bool explicit_files_{}, marks_active_{};
    void archive_marks(SessionTab view);
    size_t next_view_{};
    bool tracking_{}, restoring_{}, advance_{}, startup_{}, clearing_{};
    struct SaveItem {
        unsigned long owner, generation, revision;
        std::weak_ptr<const Document> base;
        unsigned long request{};
        bool needs_review{};
        size_t index{};
        bool copy{};
    };
    enum class Batch { Idle, Preparing, Ready, Running, Attention, Paused, Manifest, Ending };
    std::shared_ptr<SaveSelection> selection_{std::make_shared<SaveSelection>()};
    std::shared_ptr<FormatReview> formats_{std::make_shared<FormatReview>()};
    void scan_formats(size_t first = 0);
    void scanned_formats(FormatScan &scan);
    void finish_formats(bool apply, bool save = false);
    std::deque<SaveItem> waiting_;
    void propose_saves(bool first);
    void select_saves(bool stop);
    Editor *save_source(const SaveItem &item) const;
    std::shared_ptr<BatchReview> batch_review_{std::make_shared<BatchReview>()};
    std::shared_ptr<FilePicker> rescue_picker_;
    std::shared_ptr<SaveBatch> plan_;
    std::vector<std::string> batch_paths_;
    std::deque<unsigned long> batch_conflicts_;
    std::string progress_error_;
    void apply_batch();
    void cancel_batch(bool compare);
    void show_batch(std::shared_ptr<SaveBatch> plan, bool live);
    void batch_job(Operation op, size_t index = 0);
    void skip_save();
    void save_all();
    void advance_saves();
    void resume_saves(bool skip);
    void stop_saves(bool closing = false);
    void finish_saves(bool closing = false);
    void save_controls();
    void retry_dispatch();
    std::deque<SaveItem> saves_;
    std::vector<unsigned long> participants_;
    unsigned long original_{};
    Batch batch_{Batch::Idle};
    SaveBatch::Results save_results_;
    bool stopping_{};
    std::shared_ptr<Button> save_all_{std::make_shared<Button>("Save All (Ctrl+Alt+S)")};
    std::shared_ptr<Button> skip_{std::make_shared<Button>("Skip")};
    std::shared_ptr<Button> rescue_{std::make_shared<Button>("Rescue…")};
    std::shared_ptr<Button> stop_{std::make_shared<Button>("Stop")};
    void activate(size_t index, bool resume = true);
    void cycle(bool backwards);
    bool blocked() const;
    void dispatch();
    void accept_reopen(std::unique_ptr<FileJob> job);
    void accept(std::unique_ptr<FileJob> job);
    bool route_positions(const FileJob &job);
    void close_all();
    EditorWindow &window_;
    std::vector<std::shared_ptr<Editor>> tabs_;
    BufferHistory::Budget &buffer_budget_;
    int watch_fd_{-1};
    void observe_folder(const inotify_event &event, std::string_view leaf);
    std::vector<Relocation> folder_tabs(const std::string &from);
    void finish_folder(FileJob &job);
    void show_repair(const std::string &from, bool live);
    std::deque<std::unique_ptr<FileJob>> arrivals_;
    struct QueuedOpen {
        std::unique_ptr<FileJob> job;
        std::vector<Position> positions;
        bool reuse{};
        FileList::Project project{};
    };
    std::deque<QueuedOpen> queued_opens_;
    // Only one picked read is in flight, including any encoding retry.
    std::vector<Position> reading_positions_;
    FileList::Project reading_project_;
    std::optional<FileList> pending_collection_;
    bool reading_selection_{};
    std::vector<ListEntry> failed_opens_;
    std::vector<std::shared_ptr<RecoveryStore>> offered_;
    std::shared_ptr<Button> previous_{std::make_shared<Button>("<")};
    std::shared_ptr<Button> next_{std::make_shared<Button>(">")};
    std::shared_ptr<Button> close_{std::make_shared<Button>("Close")};
    size_t active_{};
    unsigned long serial_{}, negotiation_{};
    TimerId retry_{};
    TimerId launcher_timer_{};
    struct LaunchRecord { pid_t pid; unsigned long owner; Launcher app; };
    std::vector<LaunchRecord> launchers_;
    bool committing_{}, placeholder_{true};
};

class Editor final : public Widget {
    friend class EditorTabs;
    enum class Transition { Idle, Close, Window, Batch, Nano, Calc };
    enum class PickerMode { Open, Insert, Save, Move, Copy, SpaceCopy, Compare, Patch, Locate, LocateRecent };
    struct SavePrompt {
        PickerMode mode;
        Transition after;
        unsigned long generation, space_serial;
    };
    std::optional<SavePrompt> measuring_;
    struct PendingTransition {
        Transition action{Transition::Idle};
        unsigned long revision{0};
    };

public:
    Editor(EditorWindow &window, EditorTabs &tabs, unsigned long id, BufferHistory::Budget &budget)
        : Widget("Editor"), window_(window), tabs_(tabs), id_(id), history_(budget), io_(tabs.io_) {
        for (auto &item : std::vector<std::shared_ptr<Widget>>{
                 new_, open_, insert_, pair_, versions_, reload_, save_, save_as_, move_, document_menu_, nano_, undo_, redo_, undo_group_, redo_group_, find_, mark_button_, marks_button_, wrap_, numbers_, indent_, cleanup_, defaults_, default_wrap_, default_numbers_,
                 default_encoding_, default_ending_, autosave_, reset_defaults_, keep_, copy_, locate_, recreate_, query_, previous_, next_,
                  case_, regex_, selection_, all_tabs_, replacement_, replace_, replace_all_, destination_, go_, cancel_go_,
                 compare_, format_, utf8_, bom_, le_, be_, windows_, iso_, reopen_as_, unicode_, lf_, crlf_, cr_, formats_, recent_, workspaces_,
                 space_folder_, space_check_, space_resume_, space_copy_, space_hide_, text_host_, review_, recents_, cleanup_panel_, dialog_}) add_child(item);
        for (auto &button : {space_folder_, space_check_, space_resume_, space_copy_, space_hide_}) {
            button->set_visible(false);
        }
        space_folder_->on_click.connect([this]() {
            if (!space_issue() || window_.editor != this || modal() || closing_ || saving_) return;
            auto &issue = *space_issue();
            if (!issue.attached_folder() || !open_save_folder(issue.directory))
                status("Folder changed or unavailable.", true);
        });
        space_check_->on_click.connect([this]() { check_space(); });
        space_resume_->on_click.connect([this]() { retry_save(); });
        space_copy_->on_click.connect([this]() { if (paused_save_ && window_.editor == this) choose_file(PickerMode::SpaceCopy); });
        space_hide_->on_click.connect([this]() { clear_space(); });
        text_host_->add_child(text_);
        const auto &prefs = tabs_.preferences();
        auto blank = std::make_shared<Document>();
        blank->baseline.encoding = prefs.encoding;
        blank->baseline.preferred = prefs.ending;
        buffer_ = blank->baseline;
        document_ = std::move(blank);
        refresh_format();
        apply_view(prefs.wrap, prefs.numbers);
        show_defaults(false);
        defaults_->on_click.connect([this]() {
            show_defaults(!default_wrap_->is_visible());
            arrange(bounds());
            update();
            focus_editor();
        });
        default_wrap_->on_click.connect([this]() {
            auto value = tabs_.preferences();
            value.wrap = !value.wrap;
            tabs_.save_preferences(value);
        });
        default_numbers_->on_click.connect([this]() {
            auto value = tabs_.preferences();
            value.numbers = !value.numbers;
            tabs_.save_preferences(value);
        });
        default_encoding_->on_click.connect([this]() {
            auto value = tabs_.preferences();
            value.encoding = Encoding((int(value.encoding) + 1) % 6);
            tabs_.save_preferences(value);
        });
        default_ending_->on_click.connect([this]() {
            auto value = tabs_.preferences();
            value.ending = value.ending == Buffer::lf ? Buffer::crlf : value.ending == Buffer::crlf ? Buffer::cr : Buffer::lf;
            tabs_.save_preferences(value);
        });
        autosave_->on_click.connect([this]() {
            auto value = tabs_.preferences();
            value.autosave = (value.autosave + 1) % std::size(EditorPreferences::delays);
            tabs_.save_preferences(value);
        });
        reset_defaults_->on_click.connect([this]() { tabs_.save_preferences({}, true); });
        formats_->on_click.connect([this]() { tabs_.show_formats(); });
        for (auto &button : {utf8_, bom_, le_, be_, windows_, iso_, reopen_as_, unicode_, lf_, crlf_, cr_, formats_}) button->set_visible(false);
        format_->on_click.connect([this]() {
            bool show = !bom_->is_visible();
            for (auto &button : {utf8_, bom_, le_, be_, windows_, iso_, reopen_as_, unicode_, lf_, crlf_, cr_, formats_}) button->set_visible(show);
            arrange(bounds());
            update();
        });
        utf8_->on_click.connect([this]() { set_encoding(Encoding::Utf8); });
        bom_->on_click.connect([this]() { set_encoding(Encoding::Utf8Bom); });
        le_->on_click.connect([this]() { set_encoding(Encoding::Utf16LE); });
        be_->on_click.connect([this]() { set_encoding(Encoding::Utf16BE); });
        windows_->on_click.connect([this]() { set_encoding(Encoding::Windows1250); });
        iso_->on_click.connect([this]() { set_encoding(Encoding::Iso88592); });
        reopen_as_->on_click.connect([this]() { action_reload(true); });
        unicode_->on_click.connect([this]() { action_reload(false, Encoding::Utf8); });
        lf_->on_click.connect([this]() { convert(Buffer::lf); });
        crlf_->on_click.connect([this]() { convert(Buffer::crlf); });
        cr_->on_click.connect([this]() { convert(Buffer::cr); });
        save_->set_style(ButtonStyle::Primary);
        keep_->set_visible(false);
        recreate_->set_visible(false);
        recreate_->on_click.connect([this]() { recreate(); });
        locate_->set_visible(false);
        locate_->on_click.connect([this]() {
            if (observed_.change == DiskChange::Folder) tabs_.locate_folder(*this);
            else choose_file(PickerMode::Locate);
        });
        copy_->set_visible(false);
        compare_->set_visible(false);
        compare_->on_click.connect([this]() { compare(); });
        pair_->on_click.connect([this]() {
            if (document_->preview) edit_fragment();
            else tabs_.choose_source(*this);
        });
        review_->checkpoint = [this](std::shared_ptr<const ConflictReview> review) {
            conflict_ = std::move(review);
            cancel_autosave();
            cancel_recovery();
            publish();
        };
        review_->apply->on_click.connect([this]() {
            if (review_->review()->version_preview) {
                auto item = end_review();
                return confirm_version(item, item->selected_version, false);
            }
            apply_changes(true);
        });
        review_->group->on_click.connect([this]() { apply_changes(false); });
        review_->keep->on_click.connect([this]() {
            if (review_->publishing()) return;
            if (review_->preview()) return review_->back_patch();
            auto item = end_review();
            if (item->nano && current(*item)) {
                kept_local_ = true;
                autosave_paused_ = true;
                title();
                cancel_recovery();
                publish();
                status("Local version kept as a draft. Original unchanged.");
            }
        });
        review_->patch->on_click.connect([this]() { export_patch(); });
        review_->copy->on_click.connect([this]() {
            auto item = end_review();
            if (item->nano_store) return keep_nano_copy(*item);
            if (item->version_preview) return read_version(*item, item->selected_version, Operation::ReadVersion);
            choose_file(PickerMode::Copy);
        });
        review_->reload->on_click.connect([this]() { resolve(false); });
        review_->overwrite->on_click.connect([this]() { resolve(true); });
        review_->merge->on_click.connect([this]() {
            if (review_->review()->nano_base) return apply_changes(false);
            merge_review(*end_review());
        });
        query_->set_placeholder("Find");
        replacement_->set_placeholder("Replace with");
        search_visible(false);
        destination_->set_placeholder("Line or line:column (e.g. 12:4)");
        go_visible(false);
        destination_->on_text_changed.connect([this](const std::string &) {
            go_error_.clear();
            update(status_rect_);
        });
        destination_->on_return_pressed.connect([this](const std::string &) { submit_go(); });
        go_->on_click.connect([this]() { submit_go(); });
        cancel_go_->on_click.connect([this]() { show_go(false); });
        new_->on_click.connect([this]() { tabs_.add(); });
        open_->on_click.connect([this]() { choose_file(PickerMode::Open); });
        insert_->on_click.connect([this]() { choose_file(PickerMode::Insert); });
        recent_->on_click.connect([this]() { show_recent(); });
        workspaces_->on_click.connect([this]() { tabs_.show_workspaces(); });
        recents_->workspaces->on_click.connect([this]() {
            hide_recent();
            tabs_.show_workspaces();
        });
        versions_->on_click.connect([this]() { show_versions(); });
        recents_->back->on_click.connect([this]() { hide_recent(); });
        recents_->export_recent->on_click.connect([this]() {
            auto &panel = *recents_->export_panel;
            panel.state = {};
            for (auto &item : recents_->items) {
                auto &row = panel.state.rows.emplace_back();
                row.item = item;
                if (auto *view = tabs_.recent_view(item)) row.encoding = view->interpretation;
                else for (const auto &closed : recents_->closed_tabs) {
                    if (!item.matches_view(closed.view)) continue;
                    row.encoding = closed.view.interpretation;
                    break;
                }
                row.location = item.path;
                row.selected = int(panel.state.rows.size() - 1) == recents_->list->selected();
            }
            panel.set_visible(true);
            panel.focus();
            tabs_.export_history(*this);
        });
        auto &export_panel = *recents_->export_panel;
        export_panel.check->on_click.connect([this]() { tabs_.export_history(*this); });
        export_panel.format->on_click.connect([this]() {
            auto &state = recents_->export_panel->state;
            if (state.positions && !state.plan.versioned) state.plan.versioned = true;
            else {
                state.positions = !state.positions;
                state.plan.versioned = false;
            }
            tabs_.export_history(*this);
        });
        export_panel.encoding->on_click.connect([this]() {
            auto &panel = *recents_->export_panel;
            size_t i = panel.list->selected();
            if (panel.state.plan.progress || i >= panel.state.rows.size()) return;
            auto &row = panel.state.rows[i];
            if (!row.override_encoding) row.override_encoding = Encoding::Windows1250;
            else if (*row.override_encoding == Encoding::Windows1250) row.override_encoding = Encoding::Iso88592;
            else if (*row.override_encoding == Encoding::Iso88592) row.override_encoding = Encoding::Utf16LE;
            else if (*row.override_encoding == Encoding::Utf16LE) row.override_encoding = Encoding::Utf16BE;
            else if (*row.override_encoding == Encoding::Utf16BE) row.override_encoding = Encoding::Utf8;
            else row.override_encoding.reset();
            row.approved = false;
            tabs_.export_history(*this);
        });
        export_panel.absolute->on_click.connect([this]() {
            recents_->export_panel->state.plan.folder.clear();
            tabs_.export_history(*this);
        });
        export_panel.base->on_click.connect([this]() { pick_recent_export(false, true); });
        export_panel.locate->on_click.connect([this]() { pick_recent_export(false, false); });
        export_panel.write->on_click.connect([this]() { pick_recent_export(true, false); });
        export_panel.back->on_click.connect([this]() {
            auto &panel = *recents_->export_panel;
            if (auto progress = panel.state.plan.progress) {
                auto running = ExportProgress::Running;
                progress->state.compare_exchange_strong(running, ExportProgress::Cancelled);
                return;
            }
            panel.set_visible(false);
            panel.state = {};
            window_.set_focus_scope(recents_.get());
            recents_->list->set_focus();
        });
        recents_->open->on_click.connect([this]() {
            if (!recents_->collection) return recents_->list->activate_selection();
            auto selection = std::move(*recents_->collection);
            hide_recent();
            tabs_.open_selected(selection.files, {}, std::move(selection.positions), selection.project);
        });
        recents_->switch_list->on_click.connect([this]() {
            hide_recent();
            show_recent(!recents_->closed_mode);
        });
        recents_->history->on_click.connect([this]() {
            if (!recents_->readable) return;
            bool enable = !recents_->enabled;
            auto change = [this, enable, observed = recents_->observed_at]() {
                if (tabs_.history_blocked()) return status("History change blocked. F10: review pending change.", true);
                auto job = request(Operation::SetHistory);
                job->requested_history = enable;
                job->requested_at = observed;
                status("Saving history setting…");
                tabs_.submit_profile(std::move(job));
            };
            hide_recent();
            if (enable) change();
            else dialog_->present("Disable history?", "Clear recent documents and closed tabs in all windows? Files and recovery copies are kept.",
                                  "Disable and clear", change);
        });
        recents_->repair->on_click.connect([this]() {
            hide_recent();
            tabs_.repair_paths();
        });
        recents_->remove_version->on_click.connect([this]() {
            use_version(recents_->list->selected(), VersionAction::Delete);
        });
        recents_->restore->on_click.connect([this]() {
            if (recents_->versions) return use_version(recents_->list->selected(), VersionAction::Restore);
            hide_recent();
            tabs_.restore();
        });
        recents_->reset->on_click.connect([this]() {
            if (recents_->versions) {
                hide_recent();
                return show_versions(true);
            }
            hide_recent();
            dialog_->present("Clear saved session?", "Stop remembering tabs in this window. Files and recovery copies are kept.",
                             "Clear session", [this]() { tabs_.clear_session(); });
        });
        recents_->locate->on_click.connect([this]() {
            int i = recents_->list->selected();
            if (i < 0 || size_t(i) >= recents_->items.size()) return;
            if (recents_->closed_mode) {
                hide_recent();
                return tabs_.repair_closed(recents_->closed_tabs, i, recents_->observed_at);
            }
            auto item = recents_->items[i];
            hide_recent();
            locate_recent(item, recents_->observed_at);
        });
        recents_->list->on_activated.connect([this](int i) {
            if (recents_->report) return;
            if (recents_->versions) return use_version(i, VersionAction::Preview);
            if (recents_->choosing) {
                if (i < 0 || size_t(i) >= recents_->sources.size()) return;
                auto id = recents_->sources[i];
                hide_recent();
                if (!id && i >= 2) return compare_document(0, nullptr, false, false,
                    i == 2 ? ClipboardScope::Document : ClipboardScope::Selection);
                if (!id) return choose_file(i == 0 ? PickerMode::Compare : PickerMode::Patch);
                return compare_document(id);
            }
            if (i < 0 || size_t(i) >= recents_->items.size()) return;
            if (recents_->closed_mode) {
                auto id = recents_->ids[i];
                hide_recent();
                return tabs_.reopen_last(id);
            }
            auto item = recents_->items[i];
            hide_recent();
            ++generation_;
            check_recent(item, recents_->observed_at);
        });
        recents_->forget->on_click.connect([this]() {
            int index = recents_->list->selected();
            if (index < 0) return;
            if (recents_->versions) return use_version(index, VersionAction::Copy);
            if (size_t(index) >= recents_->items.size()) return;
            auto job = request(Operation::Forget);
            job->closed_mode = recents_->closed_mode;
            if (job->closed_mode) job->closed_id = recents_->ids[index];
            job->requested_at = recents_->observed_at;
            job->entry = recents_->items[index];
            hide_recent();
            tabs_.submit_profile(std::move(job));
        });
        recents_->clear->on_click.connect([this]() {
            if (auto item = recents_->versions) {
                hide_recent();
                dialog_->present(item->damaged_archive ? "Reset the entire version archive?" : "Clear previous versions?",
                    item->damaged_archive ? "Delete saved versions of ALL documents? Files and recovery copies are kept." :
                    "Delete all versions for this path? The current file and buffer are kept.", "Delete versions", [this, item]() {
                        if (!current(*item) || saving_ || closing_) return status("Document changed. History kept.", true);
                        auto job = request(Operation::ClearVersions);
                        job->archive = item->archive;
                        job->damaged_archive = item->damaged_archive;
                        tabs_.submit_profile(std::move(job));
                    });
                return;
            }
            if (recents_->items.empty()) return;
            hide_recent();
            bool closed = recents_->closed_mode;
            dialog_->present(closed ? "Clear closed tabs?" : "Clear recent documents?",
                closed ? "Remove all closed tabs for this account? Files will be kept." : "Remove the listed positions? Files will be kept.",
                "Clear history", [this, closed, entries = recents_->items, observed = recents_->observed_at]() {
                    auto job = request(Operation::ClearRecent);
                    job->closed_mode = closed;
                    job->requested_at = observed;
                    job->clear_selection = entries;
                    tabs_.submit_profile(std::move(job));
                });
        });
        reload_->on_click.connect([this]() { action_reload(); });
        keep_->on_click.connect([this]() {
            notice({});
            status("Buffer kept. Use Save as to save a copy.");
            focus_editor();
        });
        copy_->on_click.connect([this]() { choose_file(PickerMode::Copy); });
        save_->on_click.connect([this]() {
            if (!document_->preview) return save_document(false);
            if (!text_->copy()) status("Select text to copy first.", true);
        });
        save_as_->on_click.connect([this]() { save_document(true); });
        move_->on_click.connect([this]() {
            if (saving_ || closing_ || modal() || !tabs_.autosave_ready()) return;
            ++generation_;
            interactive_ = {generation_, Operation::CheckMove};
            status("Checking pending moves…");
            io_.submit(request(Operation::CheckMove));
        });
        nano_->on_click.connect([this]() { edit_in_nano(); });
        document_menu_->on_click.connect([this]() {
            if (modal() || closing_) return;
            dialog_->present("Document", "Open CSV or TSV in SzpontCalc (Ctrl+Shift+K) or show the file in its folder.",
                             "Open in SzpontCalc", [this]() { open_in_calc(); },
                             "Show in folder", [this]() { tabs_.reveal_active(); });
        });
        undo_->on_click.connect([this]() { if (document_->preview) page(true); else history(false); });
        redo_->on_click.connect([this]() { if (document_->preview) page(false); else history(true); });
        undo_group_->on_click.connect([this]() { tabs_.replace_group(nullptr, false); });
        redo_group_->on_click.connect([this]() { tabs_.replace_group(nullptr, true); });
        mark_button_->on_click.connect([this]() { tabs_.toggle_bookmark(); });
        marks_button_->on_click.connect([this]() { tabs_.bookmarks(0); });
        find_->on_click.connect([this]() { show_search(!query_->is_visible()); });
        wrap_->on_click.connect([this]() { toggle_wrap(); focus_editor(); });
        numbers_->on_click.connect([this]() { toggle_numbers(); focus_editor(); });
        indent_->on_click.connect([this]() { preview_indent(); });
        cleanup_->on_click.connect([this]() {
            if (modal() || closing_ || saving_ || document_->preview) return;
            cleanup_revision_ = revision_;
            cleanup_generation_ = generation_;
            cleanup_panel_->present(text_->view_state(), buffer_.text.size());
        });
        cleanup_panel_->refresh.connect([this]() {
            if (!cleanup_current()) return finish_cleanup(false);
            cleanup_panel_->preview(buffer_.cleanup(cleanup_panel_->view, cleanup_panel_->options));
        });
        cleanup_panel_->cancel->on_click.connect([this]() { finish_cleanup(false); });
        cleanup_panel_->apply->on_click.connect([this]() { finish_cleanup(true); });
        previous_->on_click.connect([this]() { navigate(true); });
        next_->on_click.connect([this]() { navigate(false); });
        query_->on_return_pressed.connect([this](const std::string &) { navigate(false); });
        query_->on_text_changed.connect([this](const std::string &) { refresh_search(); });
        regex_->on_click.connect([this]() {
            regex_mode_ = !regex_mode_;
            regex_->set_accent(regex_mode_);
            query_->set_placeholder(regex_mode_ ? "Find (POSIX ERE)" : "Find");
            replacement_->set_placeholder(regex_mode_ ? "Replace with ($0, $1…$9, \\n)" : "Replace with");
            refresh_search();
        });
        case_->on_click.connect([this]() {
            match_case_ = !match_case_;
            case_->set_accent(match_case_);
            refresh_search();
        });
        selection_->on_click.connect([this]() {
            if (!text_->limit_to_selection(!text_->selection_limited()))
                return status("Select text to restrict the search.", true);
            selection_->set_accent(text_->selection_limited());
            update(status_rect_);
            update(count_rect_);
        });
        all_tabs_->on_click.connect([this]() {
            across_ = !across_;
            all_tabs_->set_accent(across_);
            selection_->set_enabled(!across_);
            previous_->set_enabled(!across_);
            replace_->set_enabled(!across_);
            next_->set_text(across_ ? "Find all" : "Next");
            replace_all_->set_text(across_ ? "Preview" : "Replace all");
            refresh_search();
            query_->set_focus();
        });
        replace_->on_click.connect([this]() { replace(false); });
        replace_all_->on_click.connect([this]() { replace(true); });
        replacement_->on_return_pressed.connect([this](const std::string &) { replace(false); });
        dialog_->on_dismissed.connect([this]() {
            version_prompt_.reset();
            if (review_->is_visible()) {
                window_.set_focus_scope(review_.get());
                review_->keep->set_focus();
                return;
            }
            if (awaiting_replace_) {
                awaiting_replace_ = false;
                schedule_autosave();
                status("Save cancelled. Buffer kept.");
            }
            text_->set_focus();
        });
        connect_area(text_);
    }

    void connect_area(const std::shared_ptr<TextArea> &area) {
        area->on_edit.connect([this](const TextArea::Change &change) {
            if (document_->preview) {
                // Also reject asynchronous primary-selection pastes.
                rejected_edit_ = text_->view_state();
                return;
            }
            buffer_.edit(change);
            bookmarks_.edit(change, buffer_.text);
            history_.edit(change);
        });
        area->on_changed.connect([this]() { changed(); });
        area->on_cursor.connect([this]() {
            update(status_rect_);
            if (!position_timer_ && !document_->path.empty() && !closing_) {
                position_timer_ = Application::instance()->set_timeout(2000, [this]() {
                    position_timer_ = 0;
                    remember_position();
                    tabs_.checkpoint();
                });
            }
            if (query_->is_visible()) update(count_rect_);
        });
    }

    void shutdown() {
        cancel_clipboard_compare();
        nano_watch_.reset();
        history_.clear();
        cancel_page();
        cancel_export();
        if (export_timer_) Application::instance()->cancel_timer(std::exchange(export_timer_, 0));
        cancel_autosave();
        if (position_timer_) Application::instance()->cancel_timer(position_timer_);
        if (recent_timer_) Application::instance()->cancel_timer(std::exchange(recent_timer_, 0));
        if (!allow_close_) remember_position();
        stop_monitor();
        cancel_recovery();
        // The display may disconnect without going through the close guard.
        if (!allow_close_ && (!closing_ || revision_ != closing_revision_) && (dirty() || saving_)) publish();
    }

    void recovered(std::shared_ptr<FileJob> item) {
        if (!item->snapshot) {
            if (!item->recovery_error.empty() && !error_) status(item->recovery_error, true);
            return;
        }
        const bool detached = !item->snapshot->detached_path.empty();
        const bool divergent = bool(item->snapshot->disk);
        const auto &intent = item->snapshot->document.unresolved;
        auto label = item->path.empty() ? msg_id("Untitled") : display_path(item->path);
        if (intent) {
            label = display_path(intent->target.path);
            label += intent->recreates() && item->snapshot->publication == StoreResult::NotPublished ?
                     msg_id("\nSave recreates the file only if the name is free.") :
                     intent->splits_link() && item->snapshot->publication == StoreResult::NotPublished ?
                     msg_id("\nSave asks again before splitting this name.") :
                     item->snapshot->publication == StoreResult::SyncPending ? msg_id("\nSave retries folder sync only.") :
                     item->snapshot->publication == StoreResult::NotPublished ? msg_id("\nSave finishes the prepared revision.") :
                     msg_id("\nOutcome unknown. Save checks both files again.");
            label += msg_id(" Save as writes a separate copy.");
        } else {
            label += divergent && item->snapshot->review ? msg_id("\nResume review with matching choices only.")
                : divergent ? msg_id("\nCompare restores your edits as Local for merging.")
                : item->op == Operation::Open && item->error.empty()
                ? msg_id("\nCancel keeps the disk version and snapshot.") : msg_id("\nCancel keeps the snapshot for later.");
        }
        if (item->snapshot->nano) label += item->store->nano_emergency()
            ? msg_id("\nEmergency .save copy. The separate nano file is kept.")
            : msg_id("\nClose nano before restoring or discarding this result.");
        dialog_->present(item->snapshot->nano ? "Recover private nano edits?" : intent ? "Recover interrupted save?" : divergent ? "Recover edits — disk changed" :
                         detached ? "File changed — recover a copy?" : "Recover unsaved document?", label,
            intent ? "Recover" : divergent ? "Compare" : detached ? "Restore copy" : "Restore", [this, item]() {
                if (!current(*item) || closing_ || saving_) return;
                auto &snapshot = *item->snapshot;
                if (snapshot.nano && !item->store->nano_current())
                    return status("nano result changed. Recovery kept.", true);
                const auto &disk = snapshot.disk ? *snapshot.disk : snapshot.document;
                if (!disk.path.empty() && disk.inspect().change != DiskChange::Unchanged)
                    snapshot.detach();
                const bool detached = !snapshot.detached_path.empty();
                const bool separate = item->op == Operation::Claim ||
                    ((detached || snapshot.document.unresolved) && snapshot.document.path.empty() && !document_->path.empty());
                auto &target = separate ? tabs_.destination() : *this;
                ++target.generation_;
                // Keep the nano lease immutable until the independent editor
                // snapshot is durable, even when restoring a detached copy.
                target.install(std::move(snapshot.document), &snapshot.buffer,
                               snapshot.nano ? std::make_shared<RecoveryStore>() : item->store);
                target.conflict_ = std::move(snapshot.review);
                // Resume the interrupted publication on the worker. A detached
                // copy keeps its original on-disk identity until the first edit.
                if (!detached && !snapshot.nano) target.schedule_recovery();
                if (snapshot.nano) {
                    target.text_->set_cursor(snapshot.line, snapshot.column);
                    target.publish(false, item->store);
                }
                else if (item->view && !item->reviewed && !detached) {
                    target.bookmarks_.restore(*item->view, *target.document_, target.buffer_.text);
                    target.apply_view(item->view->wrap, item->view->numbers);
                    target.text_->set_cursor(item->view->line, item->view->column);
                } else if (!detached) tabs_.restore_marks(target);
                tabs_.checkpoint();
                if (target.document_->unresolved) target.pending_notice();
                else target.status(detached ? msg_id("Recovered copy. Use Save as to choose a destination.") : msg_id("Recovered unsaved document — ") + target.buffer_.format());
                if ((!positions_.empty() && positions_.front().versioned) ||
                    (item->verified_position && (detached || positions_.empty() || !positions_.front().report)))
                    target.positions_.clear();
                else if (!detached && item->op == Operation::Open && item->start_line) {
                    if (separate) target.positions_ = positions_;
                    target.start_position(*item);
                }
                // Install first: Escape, failed verification and undo must all
                // retain the recovered text and its original session lease.
                if (snapshot.disk) target.compare(std::move(snapshot.disk));
            },
            "Discard", [this, item]() {
                if (!current(*item)) return;
                auto job = request(Operation::Remove);
                job->store = item->store;
                job->base = std::make_shared<Document>(std::move(item->snapshot->document));
                io_.submit(std::move(job));
            });
    }

    void pending_notice() {
        notice("Interrupted save. Save to finish or Save as for a separate copy.", false);
        status(msg_id("Pending: ") + document_->unresolved->target.path + " — " + buffer_.format());
    }

    void check_disk() {
        if (document_->path.empty() || closing_ || saving_) return;
        auto job = request(Operation::Inspect);
        job->nano = nano_watch_ && nano_watch_->finished;
        job->watch_serial = watch_serial_;
        io_.submit(std::move(job));
    }

    void inspected(const Inspection &current) {
        review_->observe(current);
        if (current == observed_) return;
        observed_ = current;
        kept_version_.reset();
        tabs_.refresh_disk();
        if (current.change != DiskChange::Unchanged) {
            cancel_autosave();
            autosave_paused_ = true;
            update(status_rect_);
        }
        title();
        switch (current.change) {
        case DiskChange::Unchanged: notice({}); break;
        case DiskChange::Contents: notice("File contents changed on disk."); break;
        case DiskChange::Replaced: notice("File replaced on disk."); break;
        case DiskChange::Deleted:
            notice(document_->can_recreate(current) ? "File missing. Recreate from this buffer or locate the original."
                   : "File missing. Check the pending save or save a copy.");
            break;
        case DiskChange::Unavailable: notice("File unavailable or access denied."); break;
        case DiskChange::Metadata: notice("File metadata changed on disk."); break;
        case DiskChange::Folder: notice("Folder moved or replaced. Locate folder (Ctrl+Shift+L)."); break;
        }
    }

    bool focus_editor() {
        if (!is_visible() || modal()) return false;
        text_->set_focus();
        return window_.focused_widget() == text_.get();
    }

    void toggle_wrap() {
        text_->set_word_wrap(!text_->word_wrap());
        wrap_->set_accent(text_->word_wrap());
        tabs_.checkpoint();
    }

    void toggle_numbers() {
        text_->set_line_numbers(!text_->line_numbers());
        numbers_->set_accent(text_->line_numbers());
        tabs_.checkpoint();
    }

    void shortcut(KeyEvent &event) {
        const auto key = event.keysym();
        if (tabs_.reviewing_disk()) return;
        if (cleanup_panel_->is_visible()) {
            if (key == XK_Escape) { finish_cleanup(false); event.accept(); }
            return;
        }
        if (recents_->is_visible()) {
            auto &panel = *recents_->export_panel;
            if (panel.is_visible()) {
                if (panel.confirm->is_visible()) {
                    if (key == XK_Escape) panel.confirm->dismiss();
                    else return;
                } else if (key == XK_Escape) panel.back->on_click();
                else if (key == XK_F4) pick_recent_export(false, false);
                else return;
            } else if (key == XK_Escape) hide_recent();
            else if (!recents_->versions && !recents_->report && !recents_->choosing && key == XK_F4) recents_->locate->on_click();
            else if (!recents_->versions && !recents_->report && !recents_->choosing && key == XK_Delete) (event.modifiers().shift ? recents_->clear : recents_->forget)->on_click();
            else return;
            event.accept();
            return;
        }
        if (review_->is_visible()) return;
        if (key == XK_Escape) {
            if (dialog_->is_visible()) dialog_->dismiss();
            else if (exporting_) cancel_export();
            else if (page_cancel_) { cancel_page(); preview_status(); }
            else if (destination_->is_visible()) show_go(false);
            else if (query_->is_visible()) show_search(false);
            return;
        }
        if (modal() || closing_) return;
        if (document_->preview && key == XK_F7) {
            if (!saving_) {
                auto cursor = text_->view_state().cursor;
                auto logical = document_->preview->first.logical + cursor;
                if (mark_ && mark_->logical == logical) mark_.reset();
                else mark_ = SelectionMark{preview_position(cursor), logical};
                preview_status();
            }
            event.accept();
            return;
        }
        if (document_->preview && key == XK_F9) return;
        if (key == XK_F10) { tabs_.review_profile(); event.accept(); return; }
        if (key == XK_F7) {
            if (event.modifiers().shift) tabs_.choose_source(*this);
            else compare();
            event.accept(); return;
        }
        if (key == XK_F8) { toggle_numbers(); event.accept(); return; }
        if (key == XK_F9) { show_versions(); event.accept(); return; }
        if (key == XK_F6) {
            toggle_wrap();
            event.accept();
            return;
        }
        if (key == XK_F3) {
            if (!query_->is_visible()) show_search(true);
            navigate(event.modifiers().shift);
            return;
        }
        if (!event.modifiers().ctrl) return;
        if (key == XK_n || key == XK_N) { tabs_.add(); event.accept(); }
        else if (key == XK_i || key == XK_I) { choose_file(PickerMode::Insert); event.accept(); }
        else if ((key == XK_l || key == XK_L) && event.modifiers().shift && !document_->path.empty()) {
            locate_->on_click();
            event.accept();
        }
        else if (key == XK_o || key == XK_O) {
            if (event.modifiers().shift) show_recent();
            else choose_file(PickerMode::Open);
            event.accept();
        }
        else if (key == XK_r || key == XK_R) action_reload();
        else if (key == XK_s || key == XK_S) save_document(event.modifiers().shift);
        else if (key == XK_f || key == XK_F) show_search(true);
        else if (key == XK_g || key == XK_G) show_go(true);
        else if (key == XK_h || key == XK_H) {
            show_search(true);
            if (!query_->text().empty()) replacement_->set_focus();
        } else if (key == XK_z || key == XK_Z) {
            history(event.modifiers().shift);
        } else if (key == XK_y || key == XK_Y) {
            history(true);
        }
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int pad = ui_px(12), gap = ThemeManager::instance().spacing();
        int row = ThemeManager::instance().control_height();
        int left = pad, top = pad;
        for (auto &button : {new_, open_, insert_, recent_, workspaces_, pair_, versions_, reload_, save_, save_as_, move_, document_menu_, nano_, undo_, redo_, undo_group_, redo_group_, find_, mark_button_, marks_button_, wrap_, numbers_, indent_, cleanup_, defaults_}) {
            int w = std::min(std::max(1, width() - 2 * pad), button->measure(bounds.size()).width);
            if (left + w > width() - pad && left > pad) { left = pad; top += row + gap; }
            button->set_bounds({left, top, w, row});
            left += w + gap;
        }
        int y = top + row + gap;
        if (space_issue()) {
            space_rect_ = {pad, y, width() - 2 * pad, row};
            y += row;
            int x = pad;
            for (auto &button : {space_folder_, space_check_, space_resume_, space_copy_, space_hide_}) {
                if (!button->is_visible()) continue;
                int w = button->measure(bounds.size()).width;
                if (x + w > width() - pad && x > pad) { x = pad; y += row + gap; }
                button->set_bounds({x, y, w, row});
                x += w + gap;
            }
            y += row + gap;
        }
        if (default_wrap_->is_visible()) {
            int x = pad;
            for (auto &button : {default_wrap_, default_numbers_, default_encoding_, default_ending_, autosave_, reset_defaults_}) {
                int w = button->measure(bounds.size()).width;
                if (x + w > width() - pad && x > pad) { x = pad; y += row + gap; }
                button->set_bounds({x, y, w, row});
                x += w + gap;
            }
            y += row + gap;
        }
        if (!notice_.empty()) {
            const int count = locate_->is_visible() ? 4 : 3;
            const int w = std::min(ui_px(108), (width() - 2 * pad - (count - 1) * gap) / count);
            int available = width() - 2 * pad - count * (w + gap);
            if (available < ui_px(280)) {
                notice_rect_ = {pad, y, width() - 2 * pad, row};
                y += row;
            } else notice_rect_ = {pad, y, available, row};
            locate_->set_bounds({width() - pad - 4 * w - 3 * gap, y, w, row});
            compare_->set_bounds({width() - pad - 3 * w - 2 * gap, y, w, row});
            recreate_->set_bounds({width() - pad - 3 * w - 2 * gap, y, w, row});
            keep_->set_bounds({width() - pad - 2 * w - gap, y, w, row});
            copy_->set_bounds({width() - pad - w, y, w, row});
            y += row + gap;
        }
        if (query_->is_visible()) {
            const int right = width() - pad, available = right - pad;
            const int nav = std::max({previous_->measure({}).width, next_->measure({}).width, regex_->measure({}).width});
            const int count = ui_px(134);
            const int options = std::max({case_->measure({}).width, selection_->measure({}).width,
                                         all_tabs_->measure({}).width, replace_->measure({}).width, replace_all_->measure({}).width});
            const bool narrow = available < ui_px(120) + std::max(count + 2 * nav, 2 * options) + 3 * gap;
            const bool wide = available >= ui_px(120) + options + count + 3 * nav + 5 * gap;
            const int field = wide ? pad + options + gap : pad;
            const int end = narrow ? right : right - (wide ? 3 : 2) * (nav + gap);
            if (wide) regex_->set_bounds({end + gap, y, nav, row});
            if (wide) case_->set_bounds({pad, y, options, row});
            query_->set_bounds({field, y, std::max(1, end - field - count - gap), row});
            count_rect_ = {end - count, y, count, row};
            if (narrow) y += row + gap;
            previous_->set_bounds({right - 2 * nav - gap, y, nav, row});
            next_->set_bounds({right - nav, y, nav, row});
            y += row + gap;
            if (wide) selection_->set_bounds({pad, y, options, row});
            replacement_->set_bounds({field, y, narrow ? available : right - field - 2 * (options + gap), row});
            if (narrow) y += row + gap;
            replace_->set_bounds({right - 2 * options - gap, y, options, row});
            replace_all_->set_bounds({right - options, y, options, row});
            y += row + gap;
            if (!wide) {
                int w = std::min(options, (available - 2 * gap) / 3);
                case_->set_bounds({pad, y, w, row});
                selection_->set_bounds({pad + w + gap, y, w, row});
                regex_->set_bounds({pad + 2 * (w + gap), y, w, row});
                y += row + gap;
            }
            all_tabs_->set_bounds({pad, y, options, row});
            y += row + gap;
        }
        if (destination_->is_visible()) {
            const int right = width() - pad, w = ui_px(78);
            const bool narrow = right - pad < ui_px(400) + 2 * gap;
            destination_->set_bounds({pad, y, std::max(1, right - pad - (narrow ? 0 : 2 * (w + gap))), row});
            if (narrow) y += row + gap;
            go_->set_bounds({right - 2 * w - gap, y, w, row});
            cancel_go_->set_bounds({right - w, y, w, row});
            y += row + gap;
        }
        if (bom_->is_visible()) {
            int columns = std::clamp((width() - 2 * pad + gap) / (ui_px(134) + gap), 2, 6);
            int w = std::min(ui_px(162), (width() - 2 * pad - (columns - 1) * gap) / columns);
            int x = pad;
            int index = 0;
            for (auto &button : {utf8_, bom_, le_, be_, windows_, iso_, reopen_as_, unicode_, lf_, crlf_, cr_, formats_}) {
                if (index && index % columns == 0) { y += row + gap; x = pad; }
                ++index;
                button->set_bounds({x, y, w, row});
                x += w + gap;
            }
            y += row + gap;
        }
        int format_width = ui_px(224);
        format_->set_bounds({pad, height() - row - pad, format_width, row});
        status_rect_ = {pad + format_width + gap, height() - row - pad,
                        width() - 2 * pad - format_width - gap, row};
        text_host_->set_bounds({pad, y, width() - 2 * pad, std::max(0, status_rect_.y - y - gap)});
        text_->set_bounds({0, 0, text_host_->width(), text_host_->height()});
        review_->arrange({0, 0, width(), height()});
        recents_->arrange({0, 0, width(), height()});
        cleanup_panel_->arrange({0, 0, width(), height()});
        dialog_->arrange({0, 0, width(), height()});
    }

protected:
    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        const bool invalid = query_->is_visible() && expression_ && !expression_->error().empty();
        if (query_->is_visible() && !query_->text().empty()) {
            auto count = std::to_string(text_->current_match()) + " / " + std::to_string(text_->match_count());
            painter.draw_text(count_rect_, document_->preview ? ui_text("Whole file") : across_ ? ui_text("All open tabs") : invalid ? ui_text("Regex error") : count, theme.caption_font(),
                              invalid ? theme.danger() : theme.text_secondary(), TextAlignment::Right);
        }
        if (!notice_.empty()) painter.draw_text(notice_rect_, render(notice_), theme.caption_font(), theme.danger());
        if (space_issue()) painter.draw_text(space_rect_, space_title() + render(space_message_), theme.caption_font(), theme.danger());
        const bool automatic = tabs_.preferences().idle_seconds() != 0;
        const int hint_width = positions_.empty() ? 0 : ui_px(152);
        painter.draw_text({status_rect_.x, status_rect_.y, std::max(0, status_rect_.width - hint_width - ui_px(automatic ? 230 : 110)), status_rect_.height},
                          render(!go_error_.empty() ? go_error_ : invalid ? expression_->error() : status_), theme.caption_font(),
                          error_ || invalid || !go_error_.empty() ? theme.danger() : theme.text_secondary());
        std::string position = ui_text("Ln ") + std::to_string(global_line() + 1) + ui_text(", Col ") + std::to_string(global_column() + 1);
        if (automatic) {
            const char *state = document_->sync_pending ? "sync pending" : document_->unresolved ? "uncertain" :
                                observed_.change != DiskChange::Unchanged ? "conflict" : autosave_paused_ || nano_watch_ ? "paused" :
                                !document_->can_autosave() ? "manual" : autosave_state_;
            position = std::string("Auto: ") + std::string(tr(state)) + "  ·  " + position;
        }
        if (!positions_.empty())
            position = std::to_string(position_index_ + 1) + "/" + std::to_string(positions_.size()) +
                       " · F4 / Shift+F4 · " + position;
        painter.draw_text(status_rect_, position, theme.caption_font(), theme.text_secondary(), TextAlignment::Right);
    }

private:
    // Use TextArea's own splice and selection translation on an unattached
    // widget. Its temporary undo entry must not duplicate the history edge.
    bool stage_replacement(TabSearch::Group &doc, BufferHistory::Step &step, std::string &error) {
        auto area = std::make_shared<TextArea>();
        area->set_bounds(text_->bounds());
        area->set_line_numbers(text_->line_numbers());
        area->set_word_wrap(text_->word_wrap());
        area->set_text(doc.buffer.text);
        if (area->text() != doc.buffer.text || !area->restore_view(text_->view_state())) return false;
        area->set_match_index([ranges = std::move(doc.hits)](const auto &, size_t, size_t, auto &hits) mutable {
            hits = std::move(ranges);
        });
        area->on_edit.connect([&doc](const TextArea::Change &change) { doc.buffer.edit(change); });
        if (!area->apply_replacement(std::move(doc.edit), true) || area->text() != doc.buffer.text ||
            !doc.buffer.valid_edit(error)) return false;
        auto view = area->view_state();
        area->on_edit.clear();
        area->set_search({}, match_case_);
        area->set_text(doc.buffer.text);
        if (!area->restore_view(view)) return false;
        connect_area(area);
        step.create(std::move(doc.buffer), std::move(area), view);
        return true;
    }

    void replace_buffer(Buffer next) {
        auto area = std::make_shared<TextArea>();
        area->set_text(next.text); // Initialize before connecting change signals.
        connect_area(area);
        BufferHistory::Step step;
        step.create(std::move(next), std::move(area));
        cross_boundary(true, step);
    }

    void cross_boundary(bool redo, BufferHistory::Step &step) {
        auto previous = text_;
        history_.prepare(step, redo, buffer_, bookmarks_, *text_);
        history_.commit(step, buffer_, bookmarks_, text_);
        history_.trim();
        attach_area(previous);
        restore_area(previous, step.incoming);
        focus_editor();
        changed();
        tabs_.checkpoint();
    }

    void attach_area(const std::shared_ptr<TextArea> &previous) {
        X11Backend::instance().cancel_pastes(previous.get());
        text_host_->remove_child(previous);
        text_host_->add_child(text_);
    }

    void restore_area(const std::shared_ptr<TextArea> &previous, TextArea::ViewState view) {
        previous->set_search({}, match_case_);
        previous->limit_to_selection(false);
        text_->set_bounds(previous->bounds());
        text_->set_line_numbers(previous->line_numbers());
        text_->set_word_wrap(previous->word_wrap());
        text_->set_show_invisibles(previous->show_invisibles());
        text_->restore_view(view);
        if (query_->is_visible()) refresh_search();
        else text_->set_search({}, match_case_);
    }

    void history(bool redo) {
        if (modal() || closing_ || document_->preview || window_.editor != this) return;
        // Only cross at the exact history boundary, even for format-only
        // changes, repeated text or edits evicted from the bounded stack.
        if (history_.native_pending(redo)) {
            const auto revision = revision_;
            if (redo) text_->redo();
            else text_->undo();
            if (!redo && revision == revision_) history_.exhausted();
            return;
        }
        if (!history_.can_cross(redo)) return;
        BufferHistory::Step step;
        cross_boundary(redo, step);
        status(redo ? "Buffer change reapplied." : "Previous buffer restored.");
    }

    void reconcile_format() {
        // Redo can restore a conversion that has since been saved.
        if (buffer_.converted && buffer_.preferred == document_->baseline.preferred &&
            buffer_.endings == document_->baseline.endings) buffer_.converted = false;
    }

    void apply_view(bool wrap, bool numbers) {
        text_->set_word_wrap(wrap);
        text_->set_line_numbers(numbers);
        wrap_->set_accent(wrap);
        numbers_->set_accent(numbers);
    }

    void show_defaults(bool show) {
        defaults_->set_accent(show);
        for (auto &button : {default_wrap_, default_numbers_, default_encoding_, default_ending_, autosave_, reset_defaults_})
            button->set_visible(show);
    }

    void refresh_defaults(bool busy) {
        const auto &p = tabs_.preferences();
        default_wrap_->set_text(p.wrap ? "Wrap: On" : "Wrap: Off");
        default_numbers_->set_text(p.numbers ? "Lines: On" : "Lines: Off");
        default_encoding_->set_text(encoding_name(p.encoding));
        default_ending_->set_text(p.ending == Buffer::lf ? "EOL: LF" : p.ending == Buffer::crlf ? "EOL: CRLF" : "EOL: CR");
        autosave_->set_text(p.idle_seconds() ? msg_id("Autosave: ") + std::to_string(p.idle_seconds()) + " s" : "Autosave: Off");
        for (auto &button : {default_wrap_, default_numbers_, default_encoding_, default_ending_, autosave_, reset_defaults_})
            button->set_enabled(!busy);
        cancel_autosave();
        if (!busy) schedule_autosave();
        update(status_rect_);
    }

    void refresh_format() {
        format_->set_text(buffer_.format());
        utf8_->set_accent(buffer_.encoding == Encoding::Utf8);
        bom_->set_accent(buffer_.encoding == Encoding::Utf8Bom);
        le_->set_accent(buffer_.encoding == Encoding::Utf16LE);
        be_->set_accent(buffer_.encoding == Encoding::Utf16BE);
        windows_->set_accent(buffer_.encoding == Encoding::Windows1250);
        iso_->set_accent(buffer_.encoding == Encoding::Iso88592);
    }

    void changed(bool published = false) {
        if (rejected_edit_) {
            auto view = *rejected_edit_;
            rejected_edit_.reset();
            text_->set_text(buffer_.text);
            text_->restore_view(view);
            return status("Read-only preview. Select text to copy or export.");
        }
        history_.observe(buffer_);
        if (picker_revision_) {
            picker_revision_->store(true);
            picker_revision_.reset();
        }
        if (!published) ++revision_;
        if (paused_save_) clear_space();
        tabs_.invalidate_source(id_);
        tabs_.refresh_disk();
        reconcile_format();
        refresh_format();
        selection_->set_accent(text_->selection_limited());
        title();
        update();
        schedule_autosave();
        if (published) return;
        if (dirty()) schedule_recovery();
        else if (recovery_published_ && !saving_ && !closing_) retire_session();
    }

    bool apply_layout(LayoutEdit edit, bool preserve_selection = true) {
        if (query_->is_visible()) show_search(false);
        text_->set_match_index([ranges = std::move(edit.ranges)](const auto &, size_t, size_t, auto &hits) mutable {
            hits = std::move(ranges);
        });
        bool applied = text_->apply_replacement(std::move(edit.replacement), preserve_selection);
        text_->set_search({}, match_case_);
        return applied;
    }

    bool cleanup_current() {
        auto current = text_->view_state();
        return !closing_ && !saving_ && !document_->preview && cleanup_revision_ == revision_ &&
            cleanup_generation_ == generation_ && current.anchor == cleanup_panel_->view.anchor &&
            current.cursor == cleanup_panel_->view.cursor;
    }

    void finish_cleanup(bool apply) {
        auto plan = std::exchange(cleanup_panel_->plan, CleanupPreview{});
        window_.set_focus_scope(nullptr);
        cleanup_panel_->set_visible(false);
        focus_editor();
        update();
        if (!cleanup_current()) return status("Document or selection changed. Preview cleanup again.", true);
        if (!apply || !plan.count() || !plan.error.empty()) return;
        if (!apply_layout(std::move(plan.edit))) return status("Cannot apply cleanup. Buffer kept.", true);
        autosave_paused_ = true;
        cancel_autosave();
        status(msg_id("Cleanup: ") + std::to_string(plan.count()) + msg_id(" changes. Ctrl+Z to undo. Save manually."));
    }

    void preview_indent() {
        if (modal() || closing_) return;
        auto view = text_->view_state();
        auto info = buffer_.indentation(view);
        auto apply = [this, view, revision = revision_, generation = generation_](bool tabs, size_t count) {
            auto current = text_->view_state();
            if (closing_ || revision != revision_ || generation != generation_ ||
                current.anchor != view.anchor || current.cursor != view.cursor)
                return status("Document or selection changed. Preview indentation again.", true);
            if (!count) return status("No indentation changes needed.");
            LayoutEdit edit;
            std::string error;
            if (!buffer_.reindent(view, tabs, edit, error)) return status(error, true);
            if (!apply_layout(std::move(edit))) return status("Cannot apply indentation. Buffer kept.", true);
            status(msg_id("Changed indentation on ") + std::to_string(count) + msg_id(" line(s). Ctrl+Z to undo."));
        };
        dialog_->present(view.anchor == view.cursor ? "Indent: whole document" : "Indent: selected lines",
            info.description() + msg_id("\nLines to change: ") + std::to_string(info.to_spaces) + msg_id(" to spaces, ") +
            std::to_string(info.to_tabs) + msg_id(" to tabs"),
            "To spaces", [apply, info]() { apply(false, info.to_spaces); },
            "To tabs", [apply, info]() { apply(true, info.to_tabs); });
    }

    void commit_format(Encoding encoding, char ending) {
        Buffer target;
        target.preferred = buffer_.preferred;
        target.converted = buffer_.converted;
        target.endings = buffer_.endings;
        target.convert_format(encoding, ending);
        if (target.encoding != buffer_.encoding || target.preferred != buffer_.preferred || target.endings != buffer_.endings)
            text_->commit_metadata({buffer_.metadata(), target.metadata()});
    }

    void set_encoding(Encoding encoding) {
        commit_format(encoding, 0);
        status(msg_id("Save format: ") + buffer_.format());
        focus_editor();
    }

    void convert(char ending) {
        commit_format(buffer_.encoding, ending);
        status(msg_id("All lines: ") + buffer_.format());
        focus_editor();
    }

    bool modal() const {
        if (tabs_.managing_workspaces() || tabs_.reviewing_formats()) return true;
        return tabs_.reviewing_disk() || tabs_.reviewing_clipboard() || tabs_.repairing() || tabs_.reviewing_batch() || tabs_.collecting() || cleanup_panel_->is_visible() || recents_->is_visible() || review_->is_visible() ||
               dialog_->is_visible() || (picker_ && picker_->is_visible());
    }

    void show_versions(bool account = false) {
        if (modal() || closing_ || saving_) return;
        account = account || document_->path.empty() || document_->unresolved;
        ++generation_;
        status(account ? "Reading account archive…" : "Reading previous versions…");
        io_.submit(request(account ? Operation::ListArchive : Operation::ListVersions));
    }

    void read_version(const FileJob &item, const SavedVersion &version, Operation op) {
        if (!current(item) || saving_ || closing_ || window_.editor != this)
            return status("Document changed. Open Versions again.", true);
        ++generation_;
        auto job = request(op);
        job->archive = item.archive;
        job->selected_version = version;
        if (op == Operation::CompareDocument) {
            job->version_preview = true;
            job->path = version.path;
            job->buffer = buffer_;
        }
        status("Checking archived version…");
        io_.submit(std::move(job));
    }

    struct VersionPrompt {
        SavedVersion version;
        bool removing;
        std::string message;
        std::string title() const {
            return (removing ? ui_text("Delete version ") : ui_text("Restore version ")) + ArchiveClock::current().caption(version.archived) + "?";
        }
        std::string body() const {
            return render(message) + "\n#" + std::to_string(version.record + 1) + " · " + display_path(version.path);
        }
        std::string action() const { return removing ? ui_text("Delete") : ui_text("Restore"); }
    };
    std::optional<VersionPrompt> version_prompt_;

    void refresh_archive() {
        recents_->filter_versions();
        if (auto &p = version_prompt_; p && dialog_->is_visible())
            dialog_->set_labels(p->title(), p->body(), p->action(), "", ui_text("Cancel"));
        if (review_->is_visible() && review_->review()->version_preview) review_->update();
    }

    void confirm_version(std::shared_ptr<FileJob> item, SavedVersion version, bool removing) {
        if (!removing && !version.restorable) return;
        version_prompt_ = VersionPrompt{version, removing, removing ?
            "Delete only this version? Earlier versions may need to be opened from the account archive." :
            dirty() ? "Replace unsaved edits in this tab? Ctrl+Z restores them. Disk stays unchanged." :
                      "Replace this buffer? Save separately to update the file."};
        auto &p = *version_prompt_;
        dialog_->present(p.title(), p.body(), p.action(), [this, item, version, removing]() {
            if (!removing) return read_version(*item, version, Operation::RestoreVersion);
            if (!current(*item) || saving_ || closing_) return status("Document changed. History kept.", true);
            auto job = request(Operation::ClearVersions);
            job->archive = item->archive;
            job->delete_one = true;
            job->selected_version = version;
            tabs_.submit_profile(std::move(job));
        });
    }

    enum class VersionAction { Preview, Restore, Copy, Delete };
    void use_version(int index, VersionAction action) {
        auto item = recents_->versions;
        auto selected = recents_->version_at(index);
        if (!selected || (action == VersionAction::Restore && !selected->restorable)) return;
        auto version = *selected;
        hide_recent();
        if (action == VersionAction::Preview || action == VersionAction::Copy)
            return read_version(*item, version, action == VersionAction::Preview ? Operation::CompareDocument : Operation::ReadVersion);
        confirm_version(item, version, action == VersionAction::Delete);
    }

    void show_recent(bool closed = false) {
        if (modal() || closing_ || saving_) return;
        ++generation_;
        remember_position();
        auto job = request(Operation::ListRecent);
        job->closed_mode = closed;
        io_.submit(std::move(job));
    }

    void pick_recent_export(bool save, bool directory) {
        auto &panel = *recents_->export_panel;
        auto &state = panel.state;
        auto &plan = state.plan;
        if (plan.progress || (panel.picker && panel.picker->is_visible())) return;
        size_t index = panel.list->selected();
        if (!save && !directory && index >= state.rows.size()) return;
        std::string suffix = state.positions ? ".positions0" : ".files0";
        panel.picker = std::make_shared<FilePicker>(save ? ui_text("Export recent documents") :
            directory ? ui_text("Choose collection base folder") : ui_text("Locate recent document"), save,
            save ? "recent" + suffix : directory ? plan.folder : state.rows[index].location, &window_);
        if (directory) {
            panel.picker->choose_directory().connect([this](const std::string &path, file_version_t parent) {
                auto &plan = recents_->export_panel->state.plan;
                plan.folder = path;
                plan.parent = parent;
                tabs_.export_history(*this);
            });
        } else if (!save) {
            panel.picker->set_multiple(true);
            panel.picker->on_paths.connect([this, index](const auto &files) {
                auto &panel = *recents_->export_panel;
                if (files.size() != 1) return panel.refresh("Select exactly one document.");
                auto &row = panel.state.rows.at(index);
                row.picked = files.front();
                row.location = files.front().path;
                row.override_encoding.reset();
                row.approved = false;
                row.selected = true;
                tabs_.export_history(*this);
            });
        } else {
            uint64_t bytes = 0;
            PositionsSize size(plan.versioned);
            for (auto id : plan.order) {
                auto &entry = plan.tabs.at(id - 1);
                if (state.positions) {
                    if (!size.add(entry)) return panel.refresh("Invalid or oversized position selection. Review again.");
                    bytes = size.bytes;
                } else bytes += entry.record.size() + 1;
            }
            panel.picker->set_save_requirements({bytes});
            panel.picker->on_save().connect([this, suffix, bytes](const FilePicker::SaveTarget &target) {
                auto &panel = *recents_->export_panel;
                if (target.path.size() < suffix.size() || target.path.compare(target.path.size() - suffix.size(), suffix.size(), suffix))
                    return panel.refresh(msg_id("Required extension: ") + suffix);
                auto publish = [this, target, bytes]() { tabs_.export_history(*this, target, bytes); };
                if (!target.version) return publish();
                panel.confirm->present("Replace existing file?", display_path(target.path) +
                    msg_id("\nThe collection will replace its contents."), "Replace", publish);
            });
        }
        panel.picker->show();
    }

    void hide_recent() {
        if (recent_timer_) Application::instance()->cancel_timer(std::exchange(recent_timer_, 0));
        window_.set_focus_scope(nullptr);
        recents_->set_visible(false);
        recents_->collection.reset();
        recents_->visible_versions.clear();
        recents_->anchor = nullptr;
        recents_->versions.reset();
        focus_editor();
        update();
    }

    size_t global_line() const {
        return text_->line() + (document_->preview ? document_->preview->first.line : 0);
    }
    size_t global_column() const {
        return text_->column() + (document_->preview && !text_->line() ? document_->preview->first.column : 0);
    }

    void remember_position(Operation op = Operation::UpdatePosition, const RecentEntry *submitted = nullptr,
                           const FileJob *origin = nullptr) {
        if (document_->path.empty() || document_->sync_pending || (!submitted && dirty())) return;
        auto job = request(op);
        if (origin) job->requested_at = origin->requested_at;
        job->entry.path = document_->path;
        job->entry.line = submitted ? submitted->line : global_line();
        job->entry.column = submitted ? submitted->column : global_column();
        tabs_.submit_profile(std::move(job));
    }

    std::unique_ptr<FileJob> request(Operation op) {
        // An idle save must not supersede a pending user operation before
        // its review, picker or confirmation has reached the UI.
        if (op == Operation::Compare || op == Operation::Merge || op == Operation::CompareDocument || op == Operation::InsertDocument ||
            op == Operation::Reload || op == Operation::ListVersions || op == Operation::ListRecent ||
            op == Operation::ListArchive || op == Operation::ReadVersion || op == Operation::RestoreVersion ||
            op == Operation::Forget || op == Operation::ClearRecent || op == Operation::SetHistory || op == Operation::FollowRename)
            interactive_ = {generation_, op};
        auto job = std::make_unique<FileJob>(op, generation_, revision_);
        job->owner = id_;
        job->base = document_;
        if (op == Operation::Save) {
            job->store = recovery_;
            job->entry.line = text_->line();
            job->entry.column = text_->column();
        }
        return job;
    }

    void guard_picker_save(FileJob &job, std::optional<uint64_t> bytes) {
        if (!picker_revision_) picker_revision_ = std::make_shared<std::atomic_bool>(false);
        job.obsolete = picker_revision_;
        job.approved_bytes = bytes;
    }

    bool current(const FileJob &job) const {
        return job.generation == generation_ && job.revision == revision_ && job.base == document_;
    }

    void choose_encoding(std::shared_ptr<FileJob> job, std::function<void(std::unique_ptr<FileJob>)> submit) {
        auto choose = [job, submit](Encoding encoding) {
            job->interpretation = encoding;
            job->preview_encoding = false;
            job->previewed = std::make_unique<Document>(std::move(job->document));
            job->document = {};
            submit(std::make_unique<FileJob>(std::move(*job)));
        };
        auto sample = [](const std::string &text) { return text.empty() ? msg_id("(unavailable)") : text; };
        auto message = "Windows-1250: " + sample(job->windows_preview) + "\nISO-8859-2: " + sample(job->iso_preview);
        auto windows = [choose]() { choose(Encoding::Windows1250); };
        auto iso = [choose]() { choose(Encoding::Iso88592); };
        auto title = msg_id("Read as…") + "  " + display_path(job->path.substr(job->path.rfind('/') + 1));
        status("Choose how to read the file, or cancel to keep the current buffer.");
        if (job->windows_preview.empty()) dialog_->present(title, message, "ISO-8859-2", iso);
        else if (job->iso_preview.empty()) dialog_->present(title, message, "Windows-1250", windows);
        else dialog_->present(title, message, "Windows-1250", windows, "ISO-8859-2", iso);
    }

    bool insertion_current(const FileJob &job) const {
        auto view = text_->view_state();
        return job.owner == id_ && window_.editor == this && current(job) && !closing_ && !saving_ &&
               !document_->preview && !document_->unresolved && view.anchor == job.anchor && view.cursor == job.cursor;
    }

    void finish_insertion(std::shared_ptr<FileJob> job) {
        if (job->generation != generation_ || closing_) return;
        if (!insertion_current(*job) || modal())
            return status("Target or selection changed. Insert again (Ctrl+I).", true);
        if (!job->error.empty()) return status(job->error, true);
        if (job->document.inspect().change != DiskChange::Unchanged)
            return status("Source changed. Select it again (Ctrl+I).", true);
        if (job->confirm) {
            // Single current match collapses the caret after the inserted text;
            // history retains the original selection, including its direction.
            if (!apply_layout(std::move(job->insertion), false)) return status("Cannot insert. Buffer kept.", true);
            autosave_paused_ = true;
            cancel_autosave();
            focus_editor();
            return status("Inserted document. Ctrl+Z to undo. Save manually.");
        }
        auto submit = [this](std::unique_ptr<FileJob> next) {
            if (!insertion_current(*next)) return status("Target changed. Insert again (Ctrl+I).", true);
            interactive_ = {generation_, next->op};
            status("Verifying insertion…");
            io_.submit(std::move(next));
        };
        auto legacy = [this, job, submit]() { choose_encoding(job, submit); };
        if (job->preview_encoding) return legacy();
        auto apply = [this, job, submit]() {
            job->confirm = true;
            job->buffer = buffer_;
            job->previewed = std::make_unique<Document>(std::move(job->document));
            job->document = {};
            submit(std::make_unique<FileJob>(std::move(*job)));
        };
        const auto &source = job->document.baseline;
        auto title = msg_id("Insert: ") + display_path(job->path.substr(job->path.rfind('/') + 1));
        auto message = source.format() + " → " + encoding_name(buffer_.encoding) + " · " +
                       std::to_string(source.text.size()) + msg_id(" UTF-8 bytes\n") + job->insert_preview;
        auto action = job->anchor == job->cursor ? "Insert" : "Replace selection";
        status("Review the source before inserting.");
        if (!job->interpretation && (!job->windows_preview.empty() || !job->iso_preview.empty()))
            dialog_->present(title, message, action, apply, "Read as…", legacy);
        else dialog_->present(title, message, action, apply);
    }

    void adopt_disk(Document next, Buffer buffer) {
        auto view = text_->view_state();
        auto line = text_->line(), column = text_->column();
        if (buffer_.text != buffer.text) {
            for (auto *offset : {&view.anchor, &view.cursor, &view.top}) {
                auto mark = Bookmark::capture(buffer_.text, *offset);
                if (auto moved = mark.locate(buffer.text, false)) *offset = *moved;
                else *offset = Utf8::grapheme_ceil(buffer.text, std::min(*offset, buffer.text.size()));
            }
        }
        ++generation_;
        conflict_.reset();
        document_ = std::make_shared<Document>(std::move(next));
        monitor_document();
        autosave_paused_ = document_->dirty(buffer);
        cancel_recovery();
        replace_buffer(std::move(buffer));
        if (!text_->restore_view(view)) text_->set_cursor(line, column);
        if (dirty()) {
            cancel_recovery();
            publish();
        }
        tabs_.checkpoint();
    }

    void complete(std::unique_ptr<FileJob> job) {
        if (job->clipboard_scope != ClipboardScope::Disabled && clipboard_generation_ == job->generation)
            clipboard_generation_.reset();
        if (interactive_ && interactive_->first == job->generation && interactive_->second == job->op)
            interactive_.reset();
        if ((job->op == Operation::Compare || job->op == Operation::Merge) && job->generation == recovery_review_)
            recovery_review_ = 0;
        if (job->external && job->op != Operation::Save) {
            if (!current(*job) || closing_ || saving_ || modal() || !job->error.empty() ||
                (watch_id_ >= 0 && !tabs_.drain_events()) || job->watch_serial != watch_serial_ ||
                !(observed_ == *job->external) || !(document_->inspect() == *job->external) ||
                (job->op != Operation::Inspect && job->document.inspect().change != DiskChange::Unchanged)) {
                check_disk();
                return status(job->error.empty() ? "Review expired. Buffer kept (Ctrl+F7)." : job->error, true);
            }
            if (job->op == Operation::Inspect) {
                kept_local_ = true;
                kept_version_ = observed_;
                cancel_autosave();
                autosave_paused_ = true;
                title();
                publish();
                return status("Local version kept as a draft. Original unchanged.");
            }
            if (job->op == Operation::Reload) {
                // A reviewed reload has a separate, explicit confirmation.
                if (!job->reviewed && (dirty() || !document_->same_identity(job->document)))
                    return status("Reload skipped. Buffer kept.", true);
                auto next = job->document.baseline;
                adopt_disk(std::move(job->document), std::move(next));
                return status(msg_id("Reloaded — ") + buffer_.format() + msg_id(" · Ctrl+Z to undo"));
            }
        }
        // A background result must never install a focus scope over another tab.
        if (!is_visible() && current(*job) &&
            (job->preview_encoding || job->op == Operation::EditRange || job->op == Operation::Compare || job->op == Operation::CompareDocument ||
             job->op == Operation::ApplyDocument || job->op == Operation::ListRecent || job->op == Operation::ListVersions ||
             job->op == Operation::ListArchive ||
             job->op == Operation::Forget || job->op == Operation::ClearRecent || job->op == Operation::SetHistory ||
             (job->op == Operation::Reload && job->generation == selected_check_))) {
            deferred_ = std::move(job);
            return;
        }
        if (job->op != Operation::InsertDocument && job->preview_encoding && job->error.empty()) {
            if (!current(*job) || modal() || saving_ || closing_) return;
            return choose_encoding(std::move(job), [this](std::unique_ptr<FileJob> chosen) {
                if (current(*chosen)) {
                    interactive_ = {chosen->generation, chosen->op};
                    io_.submit(std::move(chosen));
                }
            });
        }
        switch (job->op) {
        case Operation::MeasureSave:
            return measured(std::move(job));
        case Operation::StageNano:
            if (!job->error.empty()) {
                if (dirty()) schedule_recovery();
                return status(job->error, true);
            }
            if (!current(*job) || nano_watch_ || closing_ || saving_ || modal() || !is_visible()) {
                discard_nano(job->nano_store);
                return status("Document changed. Start nano again.", true);
            }
            launch_nano(std::move(job));
            break;
        case Operation::ReadNano:
            complete_nano(std::move(job));
            break;
        case Operation::CheckMove:
            if (job->base != document_ || job->generation != generation_ || !is_visible() || saving_ || closing_ || modal()) break;
            if (!job->error.empty()) return status(job->error, true);
            if (job->move.journal.filesystem) return review_move(job->move, job->path);
            if (document_->path.empty() || document_->preview || !document_->version.filesystem)
                return status("Open or save an editable document first.", true);
            if (document_->unresolved || document_->sync_pending || nano_watch_)
                return status("Finish the pending save or nano session first.", true);
            status("Choose an unused name. Unsaved edits stay in this tab.");
            return choose_file(PickerMode::Move);
        case Operation::Move: {
            saving_ = false;
            exporting_.reset();
            auto pending = std::exchange(pending_, PendingTransition{});
            auto again = std::move(repeat_save_);
            if (job->base != document_) return status("Tab changed. Check both move paths.", true);
            if (job->move.rebound) {
                adopt_move(std::move(job->move.rebound), job->inspection, job->requested_at, true);
                tabs_.checkpoint();
            }
            if (!dirty() && recovery_published_) retire_session();
            check_disk();
            if (job->move.result == MoveResult::Partial || job->move.result == MoveResult::SyncPending) {
                cancel_autosave();
                autosave_paused_ = true;
                autosave_state_ = "paused";
            } else schedule_autosave();
            if (!job->error.empty()) return status(job->error, job->move.result != MoveResult::Cancelled);
            status(job->move.result == MoveResult::Kept ? "Move dismissed. Files kept." : msg_id("Moved to ") + display_path(document_->path));
            if (again && again->revision == revision_ && job->move.result == MoveResult::Moved) return save_document(false, pending.action);
            if (pending.action != Transition::Idle) return transition(pending.action);
            break;
        }
        case Operation::InsertDocument:
            return finish_insertion(std::move(job));
        case Operation::Export: {
            if (export_timer_) Application::instance()->cancel_timer(std::exchange(export_timer_, 0));
            exporting_.reset();
            saving_ = false;
            auto pending = std::exchange(pending_, PendingTransition{});
            if (job->result == StoreResult::Saved) {
                mark_.reset();
                status(msg_id("Range exported — ") + job->selection->path + msg_id(" · Ctrl+O to open"));
            }
            else {
                status(job->error.empty() ? "Export not confirmed. Check the destination." : job->error, true);
                if ((job->result == StoreResult::Rejected || job->result == StoreResult::NotPublished ||
                     job->result == StoreResult::Conflict) && job->range->state != RangeExport::Cancelled &&
                    current(*job) && window_.editor == this && !closing_ && !modal() && pending.action == Transition::Idle) {
                    auto retry = std::make_shared<RangeExport>();
                    retry->first = job->range->first;
                    retry->end = job->range->end;
                    retry->utf8 = job->range->utf8;
                    dialog_->present("Range not exported", job->error,
                        "Choose another file",
                        [this, retry, generation = generation_, revision = revision_]() {
                            if (generation == generation_ && revision == revision_ && window_.editor == this)
                                choose_file(PickerMode::Copy, Transition::Idle, retry);
                        });
                }
            }
            if (job->result == StoreResult::Saved && pending.action != Transition::Idle) perform(pending.action);
            break;
        }
        case Operation::EditRange:
        case Operation::Page: {
            if (job->cancelled != page_cancel_) break;
            page_cancel_.reset();
            if (!current(*job) || closing_ || saving_) break;
            if (!job->error.empty()) { check_disk(); return status(job->error, true); }
            if (job->base->inspect().change != DiskChange::Unchanged) {
                check_disk();
                return status("Source changed. Reload (Ctrl+R) before continuing.", true);
            }
            if (job->op == Operation::EditRange) {
                preview_status();
                return tabs_.add(std::move(job->buffer));
            }
            document_ = std::make_shared<Document>(std::move(job->document));
            buffer_ = document_->baseline;
            text_->set_text(buffer_.text);
            if (job->cursor || job->anchor) {
                TextArea::Match hit{uint32_t(job->anchor), uint32_t(job->cursor)};
                text_->set_match_index([hit](const auto &, size_t, size_t, auto &hits) { hits.push_back(hit); });
                text_->navigate_match(false);
                text_->set_search({}, match_case_);
            }
            preview_status();
            break;
        }
        case Operation::ClearVersions:
            if (job->base == document_ && !closing_)
                status(job->error.empty() ? (job->delete_one ? "Version deleted." : "Version history cleared.") : job->error, !job->error.empty());
            break;
        case Operation::ReadVersion:
        case Operation::RestoreVersion:
            if (modal() || closing_ || saving_ || window_.editor != this || !current(*job))
                return status("Tab changed. Open Versions again.", true);
            if (!job->error.empty()) return status(job->error, true);
            if (job->op == Operation::ReadVersion) {
                status("Version checked.");
                return tabs_.add(std::move(job->document.baseline), true);
            }
            autosave_paused_ = true; // Restoring history promises a separate explicit save.
            replace_buffer(std::move(job->document.baseline));
            check_disk();
            status("Version restored to buffer. Ctrl+Z to undo, Ctrl+S to save.");
            break;
        case Operation::ListArchive:
        case Operation::ListVersions: {
            if (modal() || closing_ || saving_) break;
            if (!current(*job)) return status("Buffer changed. Open Versions again.");
            if (!job->error.empty() && !job->damaged_archive) return status(job->error, true);
            const bool account = job->op == Operation::ListArchive;
            if (job->versions.empty() && !job->damaged_archive) {
                if (!account) return show_versions(true);
                return status("No recoverable text versions in the account archive.");
            }
            status("Versions — F9");
            recents_->show_rows({}, false, false, std::move(job));
            recent_timer_ = Application::instance()->set_interval(1000, [this]() { recents_->filter_versions(true); });
            break;
        }
        case Operation::RetryManifest:
        case Operation::PrepareBatch:
        case Operation::MeasureRescue:
        case Operation::CheckRescue:
        case Operation::PublishRescue:
        case Operation::SelectBatch:
        case Operation::LoadBatch:
        case Operation::SkipBatch:
        case Operation::EndBatch:
        case Operation::Collection:
        case Operation::Reveal:
        case Operation::SearchTabs:
        case Operation::RecoverProfile:
        case Operation::LoadPreferences:
        case Operation::SavePreferences:
        case Operation::ResetPreferences:
        case Operation::LoadSession:
        case Operation::PreviewRelocation:
        case Operation::CommitRelocation:
        case Operation::ResolveSession:
        case Operation::SaveSession:
        case Operation::ClearSession:
        case Operation::RememberClosed:
        case Operation::ConsumeClosed:
        case Operation::RepairClosed:
            break; // Window-owned jobs are dispatched by EditorTabs.
        case Operation::Remember:
        case Operation::RenameRecent:
        case Operation::UpdateVersion:
        case Operation::UpdatePosition:
            if (!job->error.empty() && job->base == document_ && !error_ && !closing_ && !saving_)
                status(job->error, true);
            break;
        case Operation::RefreshRecent:
            if (!recent_timer_) break;
            recent_pending_ = false;
            if (job->generation != generation_) break;
            recents_->present(*job);
            break;
        case Operation::ListRecent:
        case Operation::SetHistory:
        case Operation::Forget:
        case Operation::ClearRecent:
            if (!current(*job) || modal() || closing_ || saving_) break;
            if (!job->error.empty()) {
                status(job->error, true);
                job->recent.clear();
            }
            if (job->op == Operation::SetHistory && job->error.empty())
                status(job->history_enabled ? "History enabled." : "History disabled and cleared.");
            recents_->present(*job);
            recent_pending_ = false;
            recent_timer_ = Application::instance()->set_interval(1000, [this]() {
                if (recent_pending_ || recents_->export_panel->is_visible()) return;
                auto refresh = request(Operation::RefreshRecent);
                refresh->closed_mode = recents_->closed_mode;
                refresh->recent_version = recents_->version;
                recent_pending_ = true;
                io_.submit(std::move(refresh));
            });
            break;
        case Operation::Merge:
            if (job->generation != generation_ || modal() || saving_ || closing_) break;
            if (!current(*job)) return status("Buffer changed. Compare again (F7).", true);
            if (!job->error.empty()) {
                check_disk();
                return status(job->error, true);
            }
            // A notification may have arrived after the worker's final read.
            if ((watch_id_ >= 0 && !tabs_.drain_events()) || job->watch_serial != watch_serial_ ||
                job->document.inspect().change != DiskChange::Unchanged) {
                check_disk();
                return status("Disk changed during merge. Review again (F7).", true);
            }
            adopt_disk(std::move(job->document), std::move(job->buffer));
            status(dirty() ? "Merged. Save to publish changes." : "Merged. Buffer matches disk.");
            break;
        case Operation::PreviewPatch:
        case Operation::ExportPatch: {
            auto *review = review_->review();
            if (!review || review->generation != job->generation || review->op != Operation::Compare) break;
            if (job->op == Operation::ExportPatch && job->result == StoreResult::Saved) {
                review_->show_patch(nullptr);
                review_->patch_status(msg_id("Patch exported. Document still unsaved: ") + display_path(job->selection->path));
            } else if (job->op == Operation::ExportPatch) {
                // Keep the verified bytes and hunk selection for another destination.
                if (!current(*job) || job->result == StoreResult::InspectPending || job->result == StoreResult::SyncPending)
                    review_->back_patch();
                review_->patch_status(job->error.empty() ? "Export not confirmed. Check the destination." : job->error);
            } else if (!job->error.empty()) review_->patch_status(job->error);
            else if (!current(*job) || !review_->reload->is_enabled()) review_->patch_status("Review expired. Compare again (F7).");
            else review_->show_patch(std::move(job));
            break;
        }
        case Operation::CompareDocument:
        case Operation::ApplyDocument:
            if (job->op == Operation::CompareDocument && job->nano_store) {
                if (!nano_watch_ || !nano_watch_->transfer || nano_watch_->transfer->nano_store != job->nano_store) break;
                // Keep the lease on the tab until the diff matches the live
                // revision. Typing during comparison triggers a fresh read.
                if (!current(*job) || modal() || closing_ || saving_ || !is_visible()) break;
                job->inspection = document_->inspect();
                inspected(job->inspection);
                stop_nano_watch();
            }
            if (job->generation != generation_ || modal() || closing_ || saving_) break;
            if (!current_pair(*job)) return status("Document changed or closed. Compare again (Shift+F7).", true);
            if (!job->error.empty()) {
                if (job->nano_store && job->op == Operation::CompareDocument) {
                    auto item = std::shared_ptr<FileJob>(std::move(job));
                    return dialog_->present(msg_id("Cannot compare nano edits"), message_part(item->error) + msg_id(" Recovery kept."),
                        "Keep both", [this, item]() { keep_nano_copy(*item); });
                }
                return status(job->error, true);
            }
            if (job->project_patch) return tabs_.project_patch(*this, std::move(job));
            if (job->op == Operation::ApplyDocument) commit_changes(*job);
            else review_->present(std::move(job));
            break;
        case Operation::Compare:
            if (job->nano && (!nano_watch_ || job->base != document_ || closing_ || saving_)) break;
            if (job->nano && (!current(*job) || modal() || job->watch_serial != watch_serial_)) {
                nano_watch_->handled = {};
                break;
            }
            if (job->generation != generation_ || modal() || saving_ || closing_) break;
            if (!current(*job)) return status("Buffer changed. Compare again (F7).", true);
            if (job->nano && nano_watch_->finished) {
                if (!(document_->inspect() == nano_watch_->handled) || (job->error.empty() &&
                    (!(job->inspection == nano_watch_->handled) || job->document.inspect().change != DiskChange::Unchanged))) {
                    nano_watch_->handled = {};
                    check_disk();
                    break;
                }
                stop_nano_watch(); // Disk conflict keeps autosave paused.
            }
            if (!job->error.empty()) {
                notice("Comparison unavailable. Keep local edits or save a copy.");
                return status(job->error, true);
            }
            if (job->document.inspect().change != DiskChange::Unchanged || !(document_->inspect() == job->inspection)) {
                check_disk();
                return status("Disk changed again. Review again (F7).", true);
            }
            inspected(job->inspection);
            if (job->merge_requested && job->inspection.change != DiskChange::Replaced &&
                job->overwrite_blocked.empty() && std::all_of(job->fragments.begin(), job->fragments.end(),
                    [](const auto &part) { return part.resolution == Resolution::Automatic; }))
                return merge_review(*job);
            if (job->overwrite_blocked.empty()) {
                if (job->review) review_->checkpoint(job->review);
                else if (conflict_) {
                    // A subsequent write resolved the last conflict. Do not
                    // replay its decisions if the old text reappears later.
                    conflict_.reset();
                    cancel_recovery();
                    if (dirty()) publish();
                    else retire_session();
                    title();
                }
            }
            review_->present(std::move(job));
            break;
        case Operation::Open:
        case Operation::Reload:
            if (job->error.empty() && current(*job) &&
                (closing_ || saving_ || job->document.inspect().change != DiskChange::Unchanged)) {
                check_disk();
                return status("Disk changed again. Review again (F7).", true);
            }
            if (current(*job) && !modal()) {
                if (job->op == Operation::Reload && job->generation == selected_check_) {
                    auto locate = [this, item = job->entry, time = job->requested_at]() { locate_recent(item, time); };
                    if (!job->error.empty()) {
                        status(job->error, true);
                        return dialog_->present("Cannot open recent document", message_part(job->error) + "\n" + job->entry.path,
                                                "Locate…", locate);
                    }
                    auto selected = std::shared_ptr<FileJob>(std::move(job));
                    auto open = [this, selected]() { tabs_.open_recent(*selected); };
                    status("Recent document checked.");
                    if (!selected->confirm) return open();
                    if (selected->inspection.change == DiskChange::Replaced)
                        return dialog_->present("Different document", "Open separately without transferring the original history?",
                                                "Open separately", open, "Locate original…", locate);
                    return dialog_->present("Document contents changed", "Update history and open from the start without bookmarks?",
                                            "Open current", open, "Locate…", locate);
                }
                opened(*job);
                if (job->op == Operation::Open) {
                    if (job->compare_source && job->error.empty())
                        return compare_document(0, &*job->compare_source);
                    if (!job->error.empty() && (job->reviewed || dirty())) break;
                    // Installing the disk buffer may advance the revision. Bind
                    // both prompt actions to that exact buffer, even on failure.
                    job->base = document_;
                    job->revision = revision_;
                    recovered(std::move(job));
                }
            } else if (job->generation == generation_) status("Open cancelled. New edits kept.");
            break;
        case Operation::Inspect:
            if (job->base == document_ && !saving_ && !closing_) {
                // A poll queued before the PTY result cannot settle the handoff.
                if (job->watch_serial != watch_serial_ || (nano_watch_ && nano_watch_->finished && !job->nano)) {
                    check_disk();
                    break;
                }
                bool stable = observed_ == job->inspection;
                inspected(job->inspection);
                // Wait out truncate/write sequences. Refresh only the disk
                // panel, never a patch preview or a private nano transfer.
                const auto *panel = review_->review();
                if (job->nano && nano_watch_ && !nano_watch_->transfer && !nano_watch_->failed &&
                    panel && panel->op == Operation::Compare && current(*panel) && review_->reload->is_enabled() &&
                    panel->inspection == observed_ && panel->document.inspect().change == DiskChange::Unchanged) {
                    // The final write is already on screen. Closing this panel
                    // must not start a second comparison of the same image.
                    stop_nano_watch();
                    break;
                }
                if ((stable || job->nano) && panel && panel->op == Operation::Compare &&
                    is_visible() && current(*panel) && !review_->preview() && !interactive_ &&
                    !dialog_->is_visible() && !(picker_ && picker_->is_visible()) &&
                    !review_->reload->is_enabled() && (observed_.change == DiskChange::Contents ||
                    observed_.change == DiskChange::Replaced || observed_.change == DiskChange::Unchanged)) {
                    const bool nano = nano_watch_ && !nano_watch_->transfer && !nano_watch_->failed &&
                                      observed_.change != DiskChange::Unchanged;
                    end_review();
                    if (nano) nano_watch_->handled = observed_;
                    return compare({}, nano);
                }
                if (nano_watch_) reconcile_nano(stable || job->nano);
            }
            break;
        case Operation::FollowRename: {
            if (job->base != document_ || job->watch_serial != watch_serial_) break;
            // Consume any invalidation queued while the worker read the file.
            bool drained = watch_id_ < 0 || tabs_.drain_events();
            if (job->watch_serial != watch_serial_) break;
            reset_move();
            if (!drained || job->generation != generation_ || saving_ || closing_ || modal()) {
                check_disk();
                break;
            }
            if (!job->error.empty()) {
                check_disk();
                status(job->error, true);
                if (job->picked && job->inspection.change == DiskChange::Replaced && is_visible())
                    dialog_->present("Different file or volume", "Keep this buffer and open the selection separately?",
                                     "Open separately", [this, file = *job->picked]() { tabs_.open_selected({file}); });
                break;
            }
            adopt_move(std::make_shared<Document>(std::move(job->document)), job->inspection,
                       job->requested_at, !job->recent_source);
            tabs_.checkpoint();
            if (job->recent_source) remember_recent(*job, std::move(job->reviewed));
            break;
        }
        case Operation::CheckSpace:
            if (space_issue() && (manifest_issue_ || current(*job)) && job->watch_serial == space_serial_) {
                space_message_ = message_part(job->error) + " · " + display_path(job->issue.directory);
                update();
            }
            break;
        case Operation::Save:
            saved(std::move(job));
            break;
        case Operation::Claim:
            if (current(*job) && !modal()) recovered(std::move(job));
            break;
        case Operation::Publish:
            if (job->closing_review && closing_ && job->store == recovery_) {
                closing_ = false;
                if (current(*job) && job->review == conflict_ && job->error.empty()) {
                    allow_close_ = true;
                    return tabs_.closed(*this);
                }
                if (!current(*job) || job->review != conflict_) {
                    schedule_recovery();
                    return status("Document changed. Review kept open.");
                }
            }
            if (job->store != recovery_ || job->base != document_ || job->revision != revision_ ||
                job->review != conflict_ || closing_) break;
            review_->draft_result(*job);
            if (!job->error.empty()) {
                if (!error_ || recovery_status_) {
                    status(job->error, true);
                    recovery_status_ = true;
                }
                const bool conflict = job->recovery_state == RecoveryState::Conflict;
                if (conflict && !saving_) recovery_ = std::make_shared<RecoveryStore>();
                notice(conflict ? "Recovery changed elsewhere. Creating a new draft…" :
                    job->recovery_state == RecoveryState::InspectPending ? "Checking recovery publication. Retrying…" :
                    job->recovery_state == RecoveryState::SyncPending
                    ? "Recovery copy awaiting sync. Retrying…"
                    : "Recovery unavailable. Save a copy to keep your edits.", false);
                recovery_notice_ = true;
                schedule_recovery(conflict ? 900 : 5000);
            } else {
                if (recovery_notice_) notice({});
                if (recovery_status_) status("Recovery copy saved");
            }
            break;
        case Operation::Remove:
            if (closing_ && job->store == recovery_) {
                closing_ = false;
                if (current(*job) && job->error.empty()) {
                    allow_close_ = true;
                    tabs_.closed(*this);
                    return;
                }
                // Never route new edits through an unfinished retirement.
                // A clean tab can retry just the missing barrier on close.
                if (dirty() || job->recovery_state == RecoveryState::Conflict)
                    recovery_ = std::make_shared<RecoveryStore>();
                if (dirty()) publish();
                schedule_autosave();
                if (job->error.empty()) status("New edits kept. Window remains open.");
            } else if (job->base != document_) break;
            if (!job->error.empty()) status(job->error, true);
            break;
        }
    }

    // Only rebind the disk snapshot. Both text areas, undo history, selections
    // and the recovery lease belong to this live tab, not its pathname.
    void adopt_move(std::shared_ptr<Document> next, Inspection change, unsigned long requested, bool history) {
        auto old = document_;
        bool kept = kept_local_;
        if (old->preview) cancel_page();
        tabs_.invalidate_source(id_);
        document_ = std::move(next);
        monitor_document();
        kept_local_ = kept;
        cancel_recovery();
        if (dirty()) publish();
        title();
        inspected(change);
        schedule_autosave();
        if (change.change == DiskChange::Unchanged) status(msg_id("Document moved to ") + document_->path);
        else if (document_->preview) status("Document moved and changed. Reload (Ctrl+R) to continue.");
        else status("Document moved and changed. Review changes (F7).");
        if (!history) return;
        auto recent = request(Operation::RenameRecent);
        recent->requested_at = requested;
        if (document_->preview) recent->inspection = change;
        recent->entry.path = old->path;
        recent->entry.version = old->version;
        recent->entry.parent = old->parent;
        tabs_.submit_profile(std::move(recent));
    }

    void publish(bool closing_review = false, std::shared_ptr<RecoveryStore> nano = {}) {
        if (document_->preview) return;
        recovery_published_ = true;
        auto job = request(Operation::Publish);
        job->nano_store = std::move(nano);
        job->review = conflict_;
        job->closing_review = closing_review;
        job->store = recovery_;
        job->buffer = buffer_;
        io_.submit(std::move(job));
    }

    void cancel_autosave() {
        if (autosave_timer_) Application::instance()->cancel_timer(autosave_timer_);
        autosave_timer_ = 0;
    }

    bool needs_autosave() const {
        return !closing_ && !saving_ && !conflict_ && !nano_watch_ && !autosave_paused_ && document_->can_autosave() && dirty();
    }

    void schedule_autosave() {
        cancel_autosave();
        const int seconds = tabs_.preferences().idle_seconds();
        if (!seconds || !needs_autosave()) return;
        autosave_timer_ = Application::instance()->set_timeout(seconds * 1000, [this]() {
            autosave_timer_ = 0;
            if (!tabs_.preferences().idle_seconds() || !needs_autosave()) return;
            if (!tabs_.autosave_ready() || modal() || deferred_ || batch_timer_ || move_cookie_ ||
                (interactive_ && interactive_->first == generation_)) return schedule_autosave();
            save_to(document_->path, Transition::Idle, false, nullptr, true);
        });
    }

    void schedule_recovery(int delay = 900) {
        // Bound the delay even if the user types continuously.
        if (recovery_timer_ || closing_) return;
        recovery_timer_ = Application::instance()->set_timeout(delay, [this]() {
            recovery_timer_ = 0;
            if (dirty()) publish();
        });
    }

    void cancel_recovery() {
        if (recovery_timer_) Application::instance()->cancel_timer(recovery_timer_);
        recovery_timer_ = 0;
    }

    void retire_session() {
        recovery_published_ = false;
        cancel_recovery();
        auto job = request(Operation::Remove);
        job->store = recovery_;
        if (!closing_) recovery_ = std::make_shared<RecoveryStore>();
        io_.submit(std::move(job));
    }

    void finish_close() {
        ++generation_;
        tabs_.invalidate_source(id_);
        if (position_timer_) Application::instance()->cancel_timer(std::exchange(position_timer_, 0));
        remember_position();
        closing_ = true;
        closing_revision_ = revision_;
        // Timestamp the request before waiting for profile/recovery I/O.
        // Only a successful retirement submits it to the history queue.
        pending_close_ = std::make_unique<FileJob>(Operation::RememberClosed, 0, 0);
        tabs_.drain_profile(*this);
    }

    bool dirty() const { return kept_local_ || conflict_ || document_->dirty(buffer_); }

    void notice(std::string message, bool reviewable = true) {
        const bool missing = observed_.change == DiskChange::Deleted || observed_.change == DiskChange::Replaced ||
                             observed_.change == DiskChange::Folder || observed_.change == DiskChange::Unavailable;
        if (document_->preview && !message.empty()) {
            message = missing ? "Source moved or unavailable. Locate the original (Ctrl+Shift+L)."
                              : "Source changed. Reload (Ctrl+R) to continue.";
            reviewable = false;
        }
        recovery_notice_ = false;
        notice_ = std::move(message);
        locate_->set_text(observed_.change == DiskChange::Folder ? "Folder…" : "Locate…");
        locate_->set_visible(missing && !notice_.empty() && !document_->path.empty());
        const bool can_recreate = !notice_.empty() && document_->can_recreate(observed_);
        recreate_->set_visible(can_recreate);
        compare_->set_visible(!can_recreate && reviewable && !notice_.empty() && !document_->path.empty());
        keep_->set_visible(!document_->preview && !notice_.empty());
        copy_->set_visible(!document_->preview && !notice_.empty());
        arrange(bounds());
        update();
    }

    void reset_move() {
        ++watch_serial_;
        move_cookie_ = 0;
        move_watch_ = -1;
        move_name_.clear();
    }

    void detach_watch() {
        reset_move();
        watch_id_ = -1;
        for (auto &folder : folders_) if (folder.wd >= 0)
            tabs_.release_watch(std::exchange(folder.wd, -1));
    }

    void attach_watches() {
        for (auto &folder : folders_) {
            if (folder.wd >= 0) continue;
            file_version_t now{};
            if (szpont_lversion(folder.path.c_str(), &now) || !now.filesystem) continue;
            if (!folder.id.filesystem) folder.id = now;
            if (folder.id.filesystem == now.filesystem && folder.id.inode == now.inode &&
                folder.id.generation == now.generation) folder.wd = tabs_.watch_parent(folder.path, folder.path == parent_);
        }
        watch_id_ = folders_.front().wd;
    }

    void stop_monitor() {
        detach_watch();
        auto *app = Application::instance();
        if (poll_timer_) app->cancel_timer(poll_timer_);
        if (batch_timer_) app->cancel_timer(batch_timer_);
        poll_timer_ = batch_timer_ = 0;
    }

    void observe_entry(const inotify_event &event, std::string_view name, const Editor &directory) {
        if (event.wd == watch_id_ && name == filename_) {
            // A replacement at the old name must not cancel a matched move.
            if (move_watch_ >= 0) return;
            reset_move();
            if (event.mask == IN_MOVED_FROM && event.cookie && !nano_watch_ && !saving_ && !closing_ && !modal()) {
                move_cookie_ = event.cookie;
                if (batch_timer_) Application::instance()->cancel_timer(batch_timer_);
                batch_timer_ = 0;
            }
        } else if (move_cookie_ && event.cookie == move_cookie_ && event.mask == IN_MOVED_TO &&
                   move_watch_ < 0 && !saving_ && !closing_ && !modal()) {
            move_watch_ = event.wd;
            move_name_ = name;
            move_parent_ = directory.document_->parent;
            move_path_ = directory.parent_ + (directory.parent_ == "/" ? "" : "/") + move_name_;
        } else if (event.wd == move_watch_ && name == move_name_) {
            // Re-read after a concurrent write, but never follow a replacement.
            if (event.mask & (IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB)) ++watch_serial_;
            else reset_move();
        } else return;
        if (!batch_timer_) {
            batch_timer_ = Application::instance()->set_timeout(120, [this]() {
                batch_timer_ = 0;
                if (move_watch_ >= 0 && !saving_ && !closing_ && !modal()) {
                    auto job = request(Operation::FollowRename);
                    job->watch_serial = watch_serial_;
                    job->destination_parent = move_parent_;
                    job->path = move_path_;
                    return io_.submit(std::move(job));
                }
                if (move_cookie_) reset_move();
                check_disk();
            });
        }
    }

    void monitor_document() {
        stop_monitor();
        if (nano_watch_ && !nano_watch_->transfer && (document_->path != nano_watch_->path || document_->preview ||
            !SzpontDesktop::DocumentLaunch::same_object(document_->parent, nano_watch_->parent))) stop_nano_watch();
        if (nano_watch_) nano_watch_->handled = {};
        folders_.clear();
        lost_folder_.clear();
        folder_cookie_ = 0;
        observed_ = {};
        kept_local_ = false;
        kept_version_.reset();
        if (!notice_.empty()) notice({});
        const auto &path = document_->path;
        if (path.empty()) {
            parent_.clear();
            filename_.clear();
            return;
        }
        auto slash = path.find_last_of('/');
        parent_ = slash == std::string::npos ? "." : path.substr(0, slash == 0 ? 1 : slash);
        filename_ = path.substr(slash + 1);
        folders_.push_back({parent_, document_->parent, -1});
        for (auto dir = parent_; dir.size() > 1 && dir.front() == '/';) {
            dir.resize(std::max<size_t>(1, dir.rfind('/')));
            folders_.push_back({dir, {}, -1});
        }
        attach_watches();
        poll_timer_ = Application::instance()->set_interval(1500, [this]() {
            attach_watches();
            check_disk();
        });
        // Cover changes between reading/publishing the snapshot and attaching.
        check_disk();
    }

    void title() {
        const auto &path = document_->path;
        std::string name = path.empty() ? ui_text("Untitled ") + std::to_string(id_) : display_path(path.substr(path.find_last_of('/') + 1));
        if (document_->preview) name = ui_text("[Preview] ") + name;
        if (observed_.change != DiskChange::Unchanged) name += ui_text(" [Disk change]");
        const bool modified = dirty();
        tab_->set_text((modified ? "* " : "") + name);
        if (window_.editor == this) window_.set_title(name + (modified ? " • " : " — ") + ui_text("Text Editor"));
    }

    void status(std::string text, bool error = false) {
        // FileJob errors are produced by the document worker; translate at
        // the UI boundary so the worker remains independent of session state.
        recovery_status_ = false;
        status_ = std::move(text);
        error_ = error;
        update(status_rect_);
    }

    void install(Document document, Buffer *restored = nullptr, std::shared_ptr<RecoveryStore> store = {}) {
        if (space_issue()) clear_space();
        conflict_.reset();
        remember_position();
        mark_.reset();
        history_.clear();
        bookmarks_ = {};
        marks_managed_ = false;
        retire_session();
        if (restored) {
            recovery_ = std::move(store);
            recovery_published_ = true;
        }
        const bool was_preview = bool(document_->preview);
        document_ = std::make_shared<Document>(std::move(document));
        cancel_autosave();
        autosave_paused_ = false;
        autosave_state_ = "idle";
        if (destination_->is_visible()) show_go(false);
        monitor_document();
        buffer_ = restored ? std::move(*restored) : document_->baseline;
        const bool preview = bool(document_->preview);
        if (preview || was_preview) {
            across_ = regex_mode_ = false;
            regex_->set_accent(false);
            all_tabs_->set_accent(false);
            next_->set_text("Next");
            previous_->set_enabled(true);
            query_->set_placeholder(preview ? "Find in file" : "Find");
            replacement_->set_placeholder("Replace with");
            replace_all_->set_text("Replace all");
            expression_.reset();
            text_->set_search({}, match_case_);
        }
        if (preview != was_preview) {
            for (auto &button : {insert_, versions_, indent_, cleanup_, utf8_, bom_, le_, be_, windows_, iso_, lf_, crlf_, cr_,
                                 regex_, selection_, all_tabs_, replace_, replace_all_}) button->set_enabled(!preview);
            replacement_->set_enabled(!preview);
            pair_->set_text(preview ? "Edit copy (Ctrl+E)" : "Compare (Shift+F7)");
            save_->set_text(preview ? "Copy" : "Save");
            save_as_->set_text(preview ? "Export…" : "Save as");
            undo_->set_text(preview ? "‹ Page" : "Undo");
            redo_->set_text(preview ? "Page ›" : "Redo");
            text_->set_indent_mode(preview ? TextArea::IndentMode::Disabled : TextArea::IndentMode::Tabs);
            if (!preview && query_->is_visible()) refresh_search();
        }
        text_->set_text(buffer_.text);
        focus_editor();
    }

    void reconcile_nano(bool stable) {
        auto &watch = *nano_watch_;
        if (watch.launcher || watch.fd >= 0 || watch.lost) return;
        if (watch.transfer) {
            if (!watch.finished || watch.reading || closing_ || saving_ || !is_visible() || modal() || interactive_ || deferred_ ||
                batch_timer_ || !tabs_.autosave_ready()) return;
            auto job = request(Operation::ReadNano);
            job->nano_base = watch.transfer->nano_base;
            job->path = watch.transfer->document.path;
            job->nano_store = watch.transfer->nano_store;
            watch.reading = true;
            return io_.submit(std::move(job));
        }
        if (watch.finished && !(document_->inspect() == observed_)) return check_disk();
        if (observed_.change == DiskChange::Folder) {
            stop_nano_watch();
            return status("Folder changed. nano watch stopped. Buffer kept.", true);
        }
        if (watch.finished && (watch.failed || (observed_.change != DiskChange::Contents &&
                                                observed_.change != DiskChange::Replaced))) {
            const bool unchanged = observed_.change == DiskChange::Unchanged;
            const auto result = watch.result;
            stop_nano_watch();
            return status(result.empty() ? (unchanged ? "nano closed without changes." : "nano closed. Review disk changes.")
                                         : result, !unchanged || !result.empty());
        }
        if (observed_.change == DiskChange::Unchanged) nano_watch_->handled = {};
        if (!stable || watch.handled == observed_ ||
            (observed_.change != DiskChange::Contents && observed_.change != DiskChange::Replaced) ||
            !is_visible() || modal() || interactive_ || deferred_ || batch_timer_ || !tabs_.autosave_ready() ||
            document_->unresolved || document_->sync_pending) return;
        nano_watch_->handled = observed_;
        // Even a clean tab may hold the last copy of the pre-nano text.
        // Review the pinned disk image before advancing its baseline.
        compare({}, true);
    }

    void discard_nano(std::shared_ptr<RecoveryStore> store) {
        auto job = request(Operation::Remove);
        job->base.reset(); // Never discard an unrelated Save intent.
        job->store = std::move(store);
        io_.submit(std::move(job));
    }

    void keep_nano_copy(FileJob &job) {
        if (!current_pair(job)) return status("Document changed. nano recovery kept.", true);
        tabs_.add(std::move(job.document.baseline), true, job.nano_store);
    }

    // Keep the direction and viewport of the live selection. Offsets after
    // the changed span move with the suffix, including UTF-8 byte growth.
    static TextArea::ViewState nano_view(TextArea::ViewState view, std::string_view before, std::string_view after) {
        size_t first = 0, a = before.size(), b = after.size();
        while (first < a && first < b && before[first] == after[first]) ++first;
        while (a > first && b > first && before[a - 1] == after[b - 1]) { --a; --b; }
        auto map = [&](size_t at, bool right) {
            if (at > a || (at == a && (a != first || right))) return b + (at - a);
            if (at <= first) return at;
            return std::min(at, b);
        };
        auto start = std::min(view.anchor, view.cursor), end = std::max(view.anchor, view.cursor);
        auto left = map(start, true), right = map(end, start == end);
        // Multiple separated edits may surround unchanged selected text.
        if (start < end && end - start <= 256 && start < a && end > first) {
            auto selected = before.substr(start, end - start);
            auto pos = after.find(selected);
            if (pos != after.npos && after.find(selected, pos + 1) == after.npos) {
                left = pos;
                right = pos + selected.size();
            }
        }
        left = Utf8::grapheme_ceil(after, left);
        right = Utf8::grapheme_ceil(after, right);
        if (view.anchor > view.cursor) std::swap(left, right);
        view.anchor = left;
        view.cursor = right;
        view.top = Utf8::grapheme_ceil(after, map(view.top, false));
        return view;
    }

    void complete_nano(std::unique_ptr<FileJob> job) {
        if (!nano_watch_ || !nano_watch_->transfer || nano_watch_->transfer->nano_store != job->nano_store) return;
        auto &watch = *nano_watch_;
        watch.reading = false;
        if (closing_ || saving_ || modal() || !is_visible() || interactive_ || !current(*job)) return;
        if (!job->error.empty() || !job->nano_store->nano_current()) {
            autosave_paused_ = true;
            stop_nano_watch();
            return status(job->error.empty() ? "nano result changed. Recovery kept." : job->error, true);
        }
        const auto &launch = *watch.transfer;
        const bool emergency = job->nano_store->nano_emergency();
        const bool failed = watch.failed || emergency;
        const auto failure = emergency ? "nano emergency save found. Review before applying." : watch.result;
        const bool unchanged = job->buffer.text == job->nano_base->text;
        const auto disk = document_->inspect();
        inspected(disk);
        const bool review = failed || job->confirm || launch.owner != id_ || !current(launch) ||
                            disk.change != DiskChange::Unchanged || document_->unresolved || document_->sync_pending;
        if (!unchanged || failed) autosave_paused_ = true;
        if (unchanged) {
            stop_nano_watch();
            if (!failed) discard_nano(job->nano_store);
            return status(failed ? failure : disk.change == DiskChange::Unchanged ?
                          "nano closed without changes." : "nano closed. Review disk changes.", failed);
        }
        if (review) {
            // Never substitute the launch snapshot for the saved document:
            // F7 still needs the original baseline after this merge.
            if (dirty()) {
                cancel_recovery();
                publish();
            }
            ++generation_;
            auto pair = request(Operation::CompareDocument);
            pair->inspection = disk;
            pair->nano_store = job->nano_store;
            pair->nano_base = job->nano_base;
            pair->document.baseline = std::move(job->buffer);
            pair->buffer = buffer_;
            pair->source_label = failed ? "nano (interrupted)" : job->confirm ? "nano (check for truncation)" : "nano (concurrent edits)";
            status(failed ? failure : "Review nano changes. Autosave paused.", true);
            return io_.submit(std::move(pair));
        }
        stop_nano_watch();
        auto view = nano_view(text_->view_state(), buffer_.text, job->buffer.text);
        replace_buffer(std::move(job->buffer));
        if (!text_->restore_view(view) && !text_->set_cursor(job->start_line, job->start_column))
            text_->set_cursor(buffer_.endings.size());
        cancel_recovery();
        publish(false, job->nano_store);
        status("Imported nano edits — Ctrl+Z to undo, Ctrl+S to save");
    }

    void stop_nano_watch() {
        nano_watch_.reset();
        nano_->set_accent(false);
        nano_->set_text("Edit in nano");
        schedule_autosave();
        update(status_rect_);
    }

    void finish_nano(std::string error = {}) {
        auto &watch = *nano_watch_;
        watch.disconnect();
        watch.finished = true;
        watch.failed = !error.empty();
        watch.result = std::move(error);
        watch.handled = {};
        nano_->set_text("Checking…");
        if (!watch.transfer) check_disk();
    }

    void poll_nano() {
        using namespace NanoCompletion;
        auto &watch = *nano_watch_;
        Message message{};
        auto count = read(watch.fd, &message, sizeof(message));
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (count == sizeof(message)) {
            if (!watch.started && message.event == Manual) {
                watch.disconnect();
                nano_->set_text("Stop watch");
                return status("Watching nano saves · Stop watching after closing nano");
            }
            if (!watch.started && message.event == Failed) return finish_nano("Could not start nano in Szponterm.");
            if (!watch.started && message.event == Started) {
                watch.started = true;
                return status("Editing in nano · Autosave paused");
            }
            if (watch.started && message.event == Exited) {
                if (!message.code) return finish_nano();
                return finish_nano(msg_id("nano exited with code ") + std::to_string(message.code) + msg_id(". Buffer kept."));
            }
            if (watch.started && message.event == Signaled)
                return finish_nano(msg_id("nano terminated by signal ") + std::to_string(message.code) + msg_id(". Buffer kept."));
        }
        watch.disconnect();
        watch.lost = true;
        nano_->set_text("Stop watch");
        status("Lost contact with Szponterm. Verify nano has closed before resuming autosave.", true);
        check_disk();
    }

    static bool calc_path(const std::string &path) {
        if (path.size() < 4) return false;
        auto suffix = path.c_str() + path.size() - 4;
        return !strcasecmp(suffix, ".csv") || !strcasecmp(suffix, ".tsv");
    }

    void launch_calc(SzpontDesktop::DocumentLaunch::File file) {
        namespace Launch = SzpontDesktop::DocumentLaunch;
        std::vector<std::string> args{"/usr/bin/szpontcalc", file.path};
        file_version_t parent{}, version{};
        // Publication changes the directory counter. Refresh it only for the
        // pinned directory; never substitute a newer file at the same path.
        if (!calc_path(file.path) || szpont_lversion(save_folder(file.path).c_str(), &parent) ||
            !Launch::same_object(parent, file.parent) || szpont_lversion(file.path.c_str(), &version) ||
            !Launch::same_object(version, file.version) || version.changes != file.version.changes ||
            !Launch::attach(args, {{file.path, file.version, parent}}))
            return status("File or folder changed. Review before importing again.", true);
        char *argv[]{args[0].data(), args[1].data(), args[2].data(), nullptr};
        pid_t pid;
        if (posix_spawn(&pid, argv[0], nullptr, nullptr, argv, environ))
            return status("Cannot start SzpontCalc.", true);
        tabs_.track_launcher(pid, id_, EditorTabs::Launcher::Calc);
        status(msg_id("Opening import preview: ") + display_path(file.path));
    }

    void open_in_calc() {
        if (closing_ || modal()) return;
        if (saving_ || nano_watch_ || document_->unresolved || document_->sync_pending || space_issue())
            return status("Finish the pending save or nano session first.", true);
        if (access("/usr/bin/szpontcalc", X_OK)) return status("Cannot start SzpontCalc.", true);
        const bool table = calc_path(document_->path);
        if (table && document_->inspect().change != DiskChange::Unchanged) {
            check_disk();
            return status("File or folder changed. Review before importing again.", true);
        }
        if (table && !dirty()) return launch_calc({document_->path, document_->version, document_->parent});
        if (document_->preview) return status("Choose a CSV or TSV document.", true);
        auto submit = [this, base = document_, revision = revision_, generation = generation_](bool copy) {
            if (window_.editor != this || base != document_ || revision != revision_ || generation != generation_ ||
                saving_ || closing_ || nano_watch_)
                return status("Document changed. Start the import again.", true);
            if (copy) choose_file(PickerMode::Copy, Transition::Calc);
            else save_document(false, Transition::Calc);
        };
        auto copy = [submit]() { submit(true); };
        if (!table && !document_->path.empty())
            return dialog_->present("Import in SzpontCalc", "Save this buffer as a new UTF-8 CSV or TSV file?",
                                    "Save copy…", copy);
        dialog_->present("Import in SzpontCalc", "Save the current revision or create a separate UTF-8 CSV or TSV copy.",
                         "Save", [submit]() { submit(false); }, "Save copy…", copy);
    }

    void edit_in_nano() {
        if (saving_ || closing_ || modal()) return;
        if (nano_watch_) {
            if (nano_watch_->fd >= 0 || nano_watch_->finished) return;
            return dialog_->present("Watching for nano saves", "Automatic saving is paused. Close nano before resuming it.",
                "Stop watching", [this]() {
                    if (!nano_watch_) return;
                    bool lost = std::exchange(nano_watch_->lost, false);
                    finish_nano(lost ? "Terminal disconnected. Buffer kept; review any changes." :
                                nano_watch_->transfer ? "Exit status unknown. Review nano edits." : "");
                });
        }
        if (document_->preview) return status("Export a range or edit a copy before starting nano.", true);
        auto valid = [this, base = document_, generation = generation_, revision = revision_]() {
            return base == document_ && revision == revision_ && generation == generation_ &&
                   !closing_ && !saving_ && !nano_watch_ && window_.editor == this;
        };
        auto copy = [this, valid]() {
            if (!valid()) return status("Document changed. Start nano again.", true);
            choose_file(PickerMode::Copy, Transition::Nano);
        };
        if (document_->unresolved || document_->sync_pending || (document_->recovered && !document_->path.empty()) ||
            (!document_->path.empty() && document_->inspect().change != DiskChange::Unchanged)) {
            check_disk();
            return dialog_->present("Original not verified", "Review the original first or edit a new UTF-8 copy in nano.",
                                    "UTF-8 copy…", copy);
        }
        if (document_->path.empty() || dirty() || buffer_.encoding != Encoding::Utf8) {
            return dialog_->present("Edit in nano", std::string(encoding_name(buffer_.encoding)) +
                msg_id(" · Return edits to this tab via private UTF-8, or create an independent file?"),
                "Return here", [this, valid]() {
                    if (!valid() || document_->preview || document_->unresolved || document_->sync_pending ||
                        document_->inspect().change != DiskChange::Unchanged) {
                        check_disk();
                        return status("Document changed. Start nano again.", true);
                    }
                    ++generation_;
                    auto job = request(Operation::StageNano);
                    interactive_ = {generation_, job->op};
                    job->nano_store = std::make_shared<RecoveryStore>();
                    if (dirty()) {
                        cancel_recovery();
                        recovery_published_ = true;
                        job->store = recovery_;
                        job->review = conflict_;
                    }
                    job->buffer = buffer_;
                    job->cursor = text_->view_state().cursor;
                    job->start_line = text_->line();
                    job->start_column = text_->column();
                    status("Preparing private UTF-8 document…");
                    io_.submit(std::move(job));
                }, "UTF-8 copy…", copy);
        }
        launch_nano();
    }

    void launch_nano(std::unique_ptr<FileJob> transfer = {}) {
        namespace Launch = SzpontDesktop::DocumentLaunch;
        const auto &doc = *document_;
        auto fail = [&](const char *message) {
            if (transfer) discard_nano(transfer->nano_store);
            status(message, true);
        };
        if (closing_ || saving_ || modal() || !is_visible() || doc.preview ||
            (!transfer && (doc.path.empty() || dirty() || (buffer_.encoding != Encoding::Utf8 && buffer_.encoding != Encoding::Utf8Bom))))
            return fail("Document changed. Start nano again.");
        const auto &target = transfer ? transfer->document : doc;
        auto directory = target.path.substr(0, std::max<size_t>(1, target.path.rfind('/')));
        // nano counts screen cells with eight-column tabs, not UTF-8 bytes
        // or the four-column stops used by TextArea.
        const auto cursor = transfer ? transfer->cursor : text_->view_state().cursor;
        const auto &s = buffer_.text;
        if (cursor > s.size() || (cursor < s.size() && (s[cursor] & 0xc0) == 0x80))
            return fail("Invalid cursor position.");
        size_t column = 0;
        for (size_t i = cursor ? s.rfind('\n', cursor - 1) + 1 : 0; i < cursor;) {
            auto cp = StringUtils::decode_utf8(s, i);
            if (cp == '\t') column += 8 - column % 8;
            else column += cp < 32 || cp == 127 ? 2 : std::max(0, wcwidth(cp));
        }
        if (doc.inspect().change != DiskChange::Unchanged || (transfer && !transfer->nano_store->nano_current())) {
            check_disk();
            return fail("File or folder changed. Review before launching nano.");
        }
        int channel[2];
        if (pipe2(channel, O_CLOEXEC | O_NONBLOCK) < 0) return fail("Cannot monitor nano.");
        if (channel[1] <= STDERR_FILENO) {
            int writer = fcntl(channel[1], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            close(channel[1]);
            if (writer < 0) {
                close(channel[0]);
                return fail("Cannot reserve nano notification channel.");
            }
            channel[1] = writer;
        }
        std::vector<std::string> args{Launch::opener, "--app", "nano", "--nano-completion-fd", std::to_string(channel[1]),
            "+" + std::to_string((transfer ? transfer->start_line : text_->line()) + 1) + ":" + std::to_string(column + 1), "--", target.path};
        std::vector<char *> argv;
        for (auto &arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        pid_t pid = fork();
        if (!pid) {
            close(channel[0]);
            if (fcntl(channel[1], F_SETFD, 0) < 0) _exit(127);
            setsid();
            file_version_t parent{}, file{};
            if (szpont_lversion(directory.c_str(), &parent) || !Launch::same_object(parent, target.parent) ||
                szpont_lversion(target.path.c_str(), &file) || !Launch::same_object(file, target.version) ||
                file.changes != target.version.changes) _exit(Launch::stale_result);
            execv(Launch::opener, argv.data());
            _exit(127);
        }
        close(channel[1]);
        if (pid < 0) {
            close(channel[0]);
            return fail("Cannot start xdg-open for nano.");
        }
        reset_move();
        cancel_autosave();
        nano_watch_.emplace(doc.path, doc.parent, pid, channel[0]);
        nano_watch_->transfer = std::move(transfer);
        nano_->set_accent(true);
        nano_->set_text("In nano");
        tabs_.track_launcher(pid, id_, EditorTabs::Launcher::Nano);
        status("Starting nano…");
    }

    void perform(Transition action) {
        if (action == Transition::Nano) return launch_nano();
        if (action == Transition::Window) tabs_.approve(*this);
        else if (action == Transition::Close) finish_close();
    }

    void transition(Transition action) {
        if (closing_ || modal()) return;
        if (action == Transition::Close) tabs_.closing_tab(id_);
        if (saving_) {
            pending_ = {action, revision_};
            return status("Waiting for save…");
        }
        ++generation_;
        if (!dirty()) return perform(action);
        keep_review_ = false;
        if (conflict_ && (action == Transition::Window || action == Transition::Close)) {
            auto close = [this, action, revision = revision_](bool keep) {
                if (revision != revision_) return status("Document changed. New edits kept.");
                keep_review_ = keep;
                perform(action);
            };
            return dialog_->present("Keep unfinished review?", "Keep the local buffer and choices for the next open, or discard both.",
                "Keep draft", [close]() { close(true); }, "Discard", [close]() { close(false); });
        }
        dialog_->present("Save changes before closing?", document_->unresolved ? "Save checks the prepared revision. Discard abandons it and all newer edits."
                                                        : document_->sync_pending ? "Folder sync unconfirmed. Save again to confirm your changes."
                                                        : "Discarding will lose your unsaved changes.",
            "Save", [this, action]() { save_document(false, action); },
            "Discard", [this, action, revision = revision_]() {
                if (revision == revision_) perform(action);
                else status("Document changed. New edits kept.");
            });
    }

    bool current_pair(const FileJob &job) const {
        if (!current(job) || window_.editor != this) return false;
        if (job.clipboard_scope != ClipboardScope::Disabled) return insertion_current(job);
        if (job.nano_store) return job.nano_store->nano_current();
        if (!job.source_tab) return job.version_preview || job.picked.has_value();
        auto *other = tabs_.source(job.source_tab);
        return other && other != this && other->revision_ == job.source_revision && other->document_ == job.source_base;
    }

    void export_patch() {
        const auto *review = review_->review();
        if (!review || review->op != Operation::Compare || !current(*review) || saving_ || closing_ ||
            !review_->reload->is_enabled()) return review_->patch_status("Review expired. Compare again (F7).");
        const auto *selection = review_->preview();
        if (!selection || !selection->patch_bytes) {
            auto job = request(Operation::PreviewPatch);
            job->inspection = review->inspection;
            job->buffer = buffer_;
            if (selection) {
                if (!current(*selection) || !selection->patch_selection || !(selection->inspection == review->inspection))
                    return review_->patch_status("Selection expired. Compare again (F7).");
                job->patch_selection = selection->patch_selection;
                auto &parts = job->patch_selection->parts;
                for (size_t i = 0; i < parts.size(); ++i) parts[i].selected = selection->fragments[i].selected;
            }
            review_->patch_status(selection ? "Checking both patch directions…" :
                                  ("Comparing with baseline…"), true);
            return io_.submit(std::move(job));
        }
        if (!current(*selection) || !(selection->inspection == review->inspection))
            return review_->patch_status("Review expired. Compare again (F7).");
        picker_ = std::make_shared<FilePicker>("Save File", true,
                                               document_->path + ".patch", &window_);
        picker_->set_save_requirements({selection->patch_bytes->size()});
        picker_->on_save().connect([this, bytes = review_->preview()->patch_bytes](const FilePicker::SaveTarget &target) {
            auto save = [this, bytes, target]() {
                const auto *preview = review_->preview();
                if (!preview || preview->patch_bytes != bytes || !current(*preview) || saving_ || closing_ ||
                    !review_->reload->is_enabled()) return review_->patch_status("Review expired. Compare again (F7).");
                auto job = request(Operation::ExportPatch);
                guard_picker_save(*job, bytes->size());
                job->selection = target;
                job->inspection = preview->inspection;
                job->patch_bytes = bytes;
                review_->patch_status("Publishing patch…", true);
                io_.submit(std::move(job));
            };
            if (target.version) dialog_->present("Replace file with patch?",
                literal_argument(display_path(target.path)), "Replace", save);
            else save();
        });
        picker_->show();
    }

    void cancel_clipboard_compare() {
        auto pending = std::exchange(clipboard_generation_, std::nullopt);
        if (!pending) return;
        if (interactive_ && interactive_->first == *pending) interactive_.reset();
        if (*pending == generation_) ++generation_;
        // Cancellation may synchronously invoke the callback with no data.
        X11Backend::instance().cancel_pastes(&clipboard_generation_);
    }

    void compare_document(unsigned long id, const FilePicker::OpenFile *file = nullptr, bool patch = false, bool reverse = false,
                          ClipboardScope scope = ClipboardScope::Disabled) {
        if (saving_ || closing_ || modal() || window_.editor != this) return;
        cancel_clipboard_compare();
        ++generation_;
        go_error_.clear();
        auto job = request(Operation::CompareDocument);
        if (scope != ClipboardScope::Disabled) {
            const auto view = text_->view_state();
            job->anchor = view.anchor;
            job->cursor = view.cursor;
            job->clipboard_scope = scope;
            job->source_label = msg_id(scope == ClipboardScope::Selection ? "Clipboard → selection" : "Clipboard → document");
            clipboard_generation_ = generation_;
            status("Reading clipboard… Esc to cancel.");
            read_clipboard_text(window_.backend_handle(), &clipboard_generation_,
                [this, pending = std::shared_ptr<FileJob>(std::move(job))](auto data) {
                    if (clipboard_generation_ != pending->generation) return;
                    const bool stale = !current_pair(*pending) || modal();
                    if (stale || window_.closed || !data) {
                        const bool notify = pending->generation == generation_ && !window_.closed;
                        cancel_clipboard_compare();
                        if (!notify) return;
                        return status(stale ? "Document or selection changed. Compare again (Shift+F7)." :
                                      "Clipboard text unavailable. Copy the text again.", true);
                    }
                    pending->document.saved = std::move(data->bytes);
                    pending->buffer = buffer_;
                    status("Comparing documents…");
                    io_.submit(std::make_unique<FileJob>(std::move(*pending)));
                });
            return;
        }
        if (patch) job->patch.emplace().reverse = reverse;
        if (file) job->picked = *file;
        else {
            auto *other = tabs_.source(id);
            if (!other || other == this) {
                interactive_.reset();
                return status("Source tab unavailable.", true);
            }
            job->source_tab = id;
            job->source_revision = other->revision_;
            job->source_base = other->document_;
            job->document.baseline = other->buffer_;
            job->path = other->document_->path;
            if (job->path.empty()) job->source_label = msg_id("Untitled ") + std::to_string(id);
        }
        job->buffer = buffer_;
        status(patch ? "Checking unified diff…" : "Comparing documents…");
        io_.submit(std::move(job));
    }

    void apply_changes(bool single) {
        auto job = review_->dismiss(single);
        focus_editor();
        update();
        if (!current_pair(*job)) return status("Document changed or closed. Compare again (Shift+F7).", true);
        job->op = Operation::ApplyDocument;
        job->generation = ++generation_;
        if (job->clipboard_scope != ClipboardScope::Disabled) clipboard_generation_ = generation_;
        if (job->project_patch) {
            for (auto &file : job->project_patch->files)
                if (file.id == id_) file.generation = generation_;
        }
        interactive_ = {generation_, job->op};
        status("Applying changes…");
        io_.submit(std::move(job));
    }

    void commit_changes(FileJob &job) {
        if (job.clipboard_scope == ClipboardScope::Selection) {
            if (!apply_layout(std::move(job.insertion))) return status("Cannot apply changes. Buffer kept.", true);
            return status("Changes applied. Ctrl+Z to undo.");
        }
        if (job.nano_base) {
            autosave_paused_ = true;
            cancel_autosave();
            if (job.buffer.text != buffer_.text || job.buffer.endings != buffer_.endings) {
                auto view = nano_view(text_->view_state(), buffer_.text, job.buffer.text);
                replace_buffer(std::move(job.buffer));
                text_->restore_view(view);
            }
            cancel_recovery();
            // Publish retires the companion only after a durable checkpoint.
            publish(false, job.nano_store);
            const auto disk = document_->inspect();
            inspected(disk);
            if (disk.change == DiskChange::Contents || disk.change == DiskChange::Replaced) return compare();
            return status(disk.change == DiskChange::Unchanged ? "Merged nano edits. Original unchanged." :
                          "nano closed. Review disk changes.");
        }
        // Feed one explicit range into the same transactional splice as regex
        // replacement. It records both newline maps and retains prior undo.
        if (query_->is_visible()) show_search(false);
        text_->set_match_index([](const std::string &text, size_t, size_t, std::vector<TextArea::Match> &hits) {
            hits.push_back({0, uint32_t(text.size())});
        });
        TextArea::Replacement edit;
        edit.text = std::move(job.buffer.text);
        edit.lengths.push_back(uint32_t(edit.text.size()));
        edit.metadata = {buffer_.endings, std::move(job.buffer.endings)};
        bool applied = text_->apply_replacement(std::move(edit), true);
        text_->set_search({}, match_case_);
        if (!applied) return status("Cannot apply changes. Buffer kept.", true);
        if (!text_->set_cursor(job.start_line - 1)) text_->set_cursor(buffer_.endings.size());
        status("Changes applied. Ctrl+Z to undo.");
    }

    void compare(std::unique_ptr<Document> expected = {}, bool nano = false, const DiskReview::Row *row = nullptr) {
        if (saving_ || closing_ || modal() || document_->path.empty()) return;
        if (document_->unresolved) return pending_notice();
        go_error_.clear();
        ++generation_;
        auto job = request(Operation::Compare);
        job->review = conflict_;
        job->nano = nano;
        if (row) {
            job->external = row->disk;
            job->watch_serial = row->watch;
            job->merge_requested = row->action == DiskReview::Merge;
            job->picked = FilePicker::OpenFile{document_->path, row->disk.version, document_->parent};
        }
        if (nano) {
            job->watch_serial = watch_serial_;
            job->picked = FilePicker::OpenFile{document_->path, observed_.version, document_->parent};
        }
        if (document_->recovered) recovery_review_ = generation_;
        job->reviewed = std::move(expected);
        job->path = document_->path;
        job->buffer = buffer_;
        status("Comparing base, local buffer and disk…");
        io_.submit(std::move(job));
    }

    std::shared_ptr<FileJob> end_review() {
        auto job = review_->dismiss();
        status(job->version_preview ? "Buffer kept. F9 for versions." :
               job->op == Operation::CompareDocument ? "Buffer kept. Shift+F7 to compare again." : "Buffer kept. F7 to compare again.");
        focus_editor();
        update();
        return job;
    }

    void merge_review(FileJob &item) {
        if (!current(item)) return status("Buffer changed. Compare again (F7).", true);
        ++generation_;
        auto job = request(Operation::Merge);
        job->review = item.review;
        job->external = item.external;
        if (document_->recovered) recovery_review_ = generation_;
        job->watch_serial = item.external ? item.watch_serial : watch_serial_;
        job->path = item.path;
        job->reviewed = std::make_unique<Document>(std::move(item.document));
        job->buffer = std::move(item.buffer);
        job->fragments = std::move(item.fragments);
        status("Verifying merge…");
        io_.submit(std::move(job));
    }

    void resolve(bool overwrite) {
        auto item = end_review();
        const bool split = overwrite && item->offer_split;
        dialog_->present(split ? "Save this name independently?" :
            overwrite ? "Overwrite the reviewed file?" : "Reload the reviewed file?",
            split ? std::to_string(item->document.identity.st_nlink) + msg_id(" hard links: ") + display_path(item->path) +
                msg_id("\nOnly this name changes. Others keep the disk contents.") :
            overwrite ? "All external edits will be replaced by your buffer." : "Unsaved local edits will be discarded.",
            split ? "Split and save" : overwrite ? "Overwrite" : "Reload", [this, item, overwrite, split]() {
                if (!current(*item)) return status("Buffer changed. Compare again (F7).", true);
                if (saving_ || closing_ || item->document.inspect().change != DiskChange::Unchanged ||
                    !(document_->inspect() == item->inspection)) {
                    check_disk();
                    return status("Disk changed again. Review again (F7).", true);
                }
                ++generation_;
                auto job = request(overwrite ? Operation::Save : Operation::Reload);
                job->path = item->path;
                if (!overwrite) {
                    job->external = item->inspection;
                    job->watch_serial = watch_serial_;
                }
                job->reviewed = std::make_unique<Document>(std::move(item->document));
                if (overwrite) {
                    job->split_link = split;
                    cancel_autosave();
                    saving_ = true;
                    job->buffer = std::move(item->buffer);
                }
                status(overwrite ? "Saving…" : "Reloading…");
                io_.submit(std::move(job));
            });
    }

    void action_reload(bool preview = false, std::optional<Encoding> interpretation = {}) {
        if (saving_ || closing_ || modal()) return;
        cancel_page();
        if (document_->path.empty()) {
            status("Open or save a document before reloading.", true);
            return;
        }
        ++generation_;
        auto reload = [this, preview, interpretation, base = document_, revision = revision_,
                       generation = generation_, disk = document_->inspect()]() {
            if (base != document_ || revision != revision_ || generation != generation_ || saving_ || closing_ ||
                !(document_->inspect() == disk)) {
                check_disk();
                return status("Reload skipped. Buffer kept.", true);
            }
            remember_position();
            auto job = request(Operation::Reload);
            job->path = document_->path;
            if (disk.change == DiskChange::Unchanged || disk.version.filesystem)
                job->picked = FilePicker::OpenFile{job->path, disk.version.filesystem ? disk.version : base->version, base->parent};
            job->preview_encoding = preview;
            job->interpretation = interpretation;
            status("Reloading…");
            io_.submit(std::move(job));
        };
        if (!dirty()) return reload();
        dialog_->present("Discard changes and reload?",
                         document_->sync_pending ? "Folder sync is unconfirmed. Reloading may\nlose changes. Save again to retry sync."
                                                : "Reloading will discard unsaved edits.",
                         "Reload", reload, "Save copy", [this]() { choose_file(PickerMode::Copy); });
    }

    void check_recent(const RecentEntry &item, unsigned long observed, const FilePicker::OpenFile *file = nullptr) {
        selected_check_ = generation_;
        auto job = request(Operation::Reload);
        job->requested_at = observed;
        job->entry = item;
        job->path = file ? file->path : item.path;
        if (file) job->picked = *file;
        if (auto *view = tabs_.recent_view(item)) job->recent_encoding = view->interpretation;
        status("Checking recent document…");
        io_.submit(std::move(job));
    }

    void locate_recent(const RecentEntry &item, unsigned long observed) {
        choose_file(PickerMode::LocateRecent, Transition::Idle, {}, item, observed);
    }

    void submit_move(MoveRequest move, std::optional<FilePicker::SaveTarget> target = {}) {
        if (saving_ || closing_ || modal()) return;
        ++generation_;
        reset_move();
        cancel_autosave();
        auto job = request(Operation::Move);
        job->selection = std::move(target);
        job->move = std::move(move);
        job->store = recovery_;
        job->buffer = buffer_;
        job->range = exporting_ = std::make_shared<RangeExport>();
        if (dirty() && !job->move.keep) recovery_published_ = true;
        saving_ = true;
        status(job->move.keep ? "Closing move journal…" : "Preparing move · Esc to cancel before publication");
        io_.submit(std::move(job));
    }

    void review_move(MoveRequest move, const std::string &path) {
        bool here = document_->path == path;
        auto message = display_path(move.from) + " → " + display_path(move.to);
        if (!here) message += msg_id("\nOpen the document and choose Rename / Move to finish.");
        dialog_->present("Interrupted move", message, here ? "Finish" : "Open", [this, move, here, path]() {
            if (here) submit_move(move);
            else tabs_.open(path);
        }, "Keep both", [this, move]() mutable {
            move.keep = true;
            submit_move(move);
        });
    }

    static void utf8_copy_format(Buffer &value) {
        value.encoding = value.text.compare(0, 3, "\xef\xbb\xbf") ? Encoding::Utf8 : Encoding::Utf8Bom;
    }

    void offer_utf8(std::shared_ptr<FileJob> job) {
        status(message_part(job->error) + msg_id(" Choose UTF-8 to save without loss."), true);
        if (!job->automatic && current(*job) && is_visible() && !modal() && !closing_) {
            dialog_->present(msg_id("File not saved"), message_part(job->error) + msg_id("\nSwitch to UTF-8, then save again?"), msg_id("Use UTF-8"),
                [this, job]() {
                    if (current(*job)) set_encoding(buffer_.text.compare(0, 3, "\xef\xbb\xbf") == 0 ?
                                                    Encoding::Utf8Bom : Encoding::Utf8);
                });
        }
    }

    void measured(std::shared_ptr<FileJob> job) {
        if (job->range && exporting_ == job->range) exporting_.reset();
        if (!measuring_ || measuring_->generation != job->generation) return;
        auto prompt = *measuring_;
        measuring_.reset();
        auto show = [this, job, prompt](bool prepared) {
            if (!current(*job) || window_.editor != this || saving_ || closing_ || modal() ||
                (prompt.mode == PickerMode::SpaceCopy && (!paused_save_ || prompt.space_serial != space_serial_)))
                return status("Document changed. Choose the file again.", true);
            if (job->range && job->range->state == RangeExport::Cancelled) return status("Export cancelled.");
            if (!prepared && !job->error.empty()) {
                if (job->result == StoreResult::Unrepresentable) return offer_utf8(job);
                return status(job->error, true);
            }
            auto bytes = prepared ? job->base->unresolved->contents.size() : job->output_bytes;
            status(std::to_string(bytes) + msg_id(" bytes to save"));
            show_file(prompt.mode, prepared ? Transition::Idle : prompt.after, job->range, {}, 0, bytes, prepared);
        };
        if (job->different_prepared && prompt.mode == PickerMode::Copy && prompt.after == Transition::Idle &&
            current(*job) && window_.editor == this && !saving_ && !closing_ && !modal())
            return dialog_->present("Which revision should be copied?", "The current buffer differs from the interrupted save.",
                "Current", [show]() { show(false); }, "Prepared", [show]() { show(true); });
        show(false);
    }

    void choose_file(PickerMode mode, Transition after = Transition::Idle, std::shared_ptr<RangeExport> range = {},
                     std::optional<RecentEntry> recent = {}, unsigned long observed = 0) {
        if (saving_ || closing_ || modal()) return;
        if (document_->preview && mode != PickerMode::Open && mode != PickerMode::Copy && mode != PickerMode::Locate && !recent) return;
        if (mode == PickerMode::Insert && document_->unresolved) return pending_notice();
        cancel_page();
        ++generation_;
        if (measuring_) cancel_export();
        measuring_.reset();
        if (mode == PickerMode::Save || mode == PickerMode::Copy || mode == PickerMode::SpaceCopy) {
            if (document_->preview && !range) return status("Select a range to export.", true);
            auto job = request(Operation::MeasureSave);
            if (range) job->range = exporting_ = range;
            else {
                if (mode == PickerMode::SpaceCopy) {
                    if (!paused_save_ || paused_save_->base != document_ || paused_save_->revision != revision_ ||
                        paused_save_->store != recovery_) return status("Document changed. Choose the file again.", true);
                    job->buffer = paused_save_->paused_submission();
                } else job->buffer = buffer_;
                if (mode == PickerMode::Copy && (after == Transition::Nano || after == Transition::Calc)) utf8_copy_format(job->buffer);
            }
            measuring_ = SavePrompt{mode, after, generation_, space_serial_};
            interactive_ = {generation_, job->op};
            status(range ? "Measuring export · Esc to cancel" : "Checking save size…");
            return io_.submit(std::move(job));
        }
        show_file(mode, after, {}, recent, observed);
    }

    void show_file(PickerMode mode, Transition after, std::shared_ptr<RangeExport> range,
                   std::optional<RecentEntry> recent, unsigned long observed,
                   std::optional<uint64_t> bytes = {}, bool prepared = false) {
        const bool copy = mode == PickerMode::Copy || mode == PickerMode::SpaceCopy;
        const bool save = mode == PickerMode::Save || mode == PickerMode::Move || copy;
        const char *caption = mode == PickerMode::LocateRecent ? "Locate recent document" :
                              mode == PickerMode::Move ? "Rename / Move — choose a new name" :
                              mode == PickerMode::Insert ? "Insert document at selection" :
                              mode == PickerMode::Locate ? "Locate moved document" :
                              mode == PickerMode::Patch ? "Review unified diff" :
                              mode == PickerMode::Compare ? "Compare with one document" :
                              mode == PickerMode::SpaceCopy ? "Save independent copy under a new name" :
                              copy && after == Transition::Nano ? "New UTF-8 copy for nano" :
                              copy && document_->preview ? "Export text range" :
                              copy ? "Save Copy As" : save ? "Save Document" : "Open Document";
        auto suggested = recent ? recent->path : copy ? document_->path + ".copy" : document_->path;
        if (after == Transition::Calc) {
            caption = ui_text("Save CSV or TSV for SzpontCalc");
            suggested = document_->path.empty() ? "data.csv" : calc_path(document_->path) ?
                document_->path.substr(0, document_->path.size() - 4) + ".copy" + document_->path.substr(document_->path.size() - 4) :
                document_->path + ".csv";
        }
        picker_ = std::make_shared<FilePicker>(caption, save, suggested, &window_);
        if (!save) {
            picker_->set_multiple(true);
            picker_->on_paths.connect([this, mode, recent, observed, generation = generation_, revision = revision_,
                                       view = text_->view_state()](const auto &files) {
                if (mode == PickerMode::Open) return tabs_.open_selected(files);
                if (files.size() != 1) return status("Select exactly one document.", true);
                if (generation != generation_ || revision != revision_) return status("Document changed. Choose again.", true);
                if (mode == PickerMode::Insert) {
                    auto job = request(Operation::InsertDocument);
                    job->anchor = view.anchor;
                    job->cursor = view.cursor;
                    if (!insertion_current(*job)) {
                        interactive_.reset();
                        return status("Target changed. Insert again (Ctrl+I).", true);
                    }
                    job->picked = files.front();
                    status("Reading document to insert…");
                    return io_.submit(std::move(job));
                }
                if (recent) return check_recent(*recent, observed, &files.front());
                if (mode == PickerMode::Locate) {
                    reset_move();
                    auto job = request(Operation::FollowRename);
                    job->picked = files.front();
                    job->watch_serial = watch_serial_;
                    status("Checking moved document…");
                    return io_.submit(std::move(job));
                }
                if (mode == PickerMode::Patch) {
                    auto open = [this, file = files.front(), generation, revision](bool reverse) {
                        if (generation != generation_ || revision != revision_) return status("Document changed. Choose again.", true);
                        compare_document(0, &file, true, reverse);
                    };
                    return dialog_->present("Patch direction",
                        "Forward: base → local. Reverse: local → base.",
                        "Forward", [open]() { open(false); },
                        "Reverse", [open]() { open(true); });
                }
                compare_document(0, &files.front());
            });
        } else {
            if (bytes) picker_->set_save_requirements({bytes});
            picker_->on_save().connect([this, mode, after, copy, range, prepared, bytes, base = std::weak_ptr(document_),
                                        revision = revision_, generation = generation_, serial = space_serial_](const FilePicker::SaveTarget &selected) {
                if (revision != revision_ || generation != generation_ || base.lock() != document_ || saving_ || closing_ || window_.editor != this)
                    return status("Document changed. Choose the file again.", true);
                if (after == Transition::Calc && (!calc_path(selected.path) || selected.version))
                    return status("Choose an unused .csv or .tsv filename.", true);
                if (mode == PickerMode::SpaceCopy) {
                    if (!paused_save_ || serial != space_serial_ || window_.editor != this || saving_ || closing_ ||
                        paused_save_->base != document_ || paused_save_->revision != revision_ || paused_save_->store != recovery_) return;
                    if (selected.version || !selected.parent.filesystem || selected.path == paused_save_->path ||
                        selected.path == document_->path || (paused_save_->issue.cause == EROFS &&
                        selected.parent.filesystem == paused_save_->issue.volume.filesystem))
                        return status("Choose an unused name in a writable folder.", true);
                    // A staged original still owns its journal. A separate rescue must not consume it.
                    if (space_after_.action == Transition::Batch && !document_->unresolved && !document_->sync_pending &&
                        !paused_save_->copy_intent && paused_save_->issue.phase != SavePhase::Batch &&
                        paused_save_->issue.phase != SavePhase::Recovery)
                        return save_to(selected.path, Transition::Batch, true, &selected, false, &paused_save_->paused_submission(), {}, bytes);
                    return save_to(selected.path, Transition::Idle, true, &selected, false, &paused_save_->paused_submission(), {}, bytes);
                }
                if (mode == PickerMode::Move) {
                    if (selected.version || selected.path == document_->path)
                        return status("Move requires an unused name. No file replaced.", true);
                    // A rename allocates no data file. Only a cross-volume move stages the saved disk image.
                    if (selected.parent.filesystem != document_->parent.filesystem && selected.available_bytes &&
                        *selected.available_bytes < document_->saved.size())
                        return status("Not enough space to move the file. Choose another volume.", true);
                    return submit_move({}, selected);
                }
                if (document_->preview) {
                    if (!range || saving_) return;
                    auto start = [this, range, selected, generation, revision, base, bytes]() {
                        if (generation != generation_ || revision != revision_ || base.lock() != document_ || saving_ || closing_) return;
                        range->scanned = range->bytes = 0;
                        auto job = request(Operation::Export);
                        job->approved_bytes = bytes;
                        job->selection = selected;
                        job->range = exporting_ = range;
                        saving_ = true;
                        status("Export queued · Esc to cancel");
                        export_timer_ = Application::instance()->set_interval(200, [this]() {
                            if (!exporting_) return;
                            if (exporting_->state == RangeExport::Publishing) return status("Publishing export…");
                            if (exporting_->state == RangeExport::Cancelled) return status("Cancelling export…");
                            if (!exporting_->bytes) return status(msg_id("Finding range · ") +
                                std::to_string(exporting_->scanned.load() / 1024) + msg_id(" KiB · Esc to cancel"));
                            status(msg_id(exporting_->verifying ? "Verifying" : "Exporting") + " · " +
                                   std::to_string(exporting_->bytes.load() / 1024) + msg_id(" KiB · Esc to cancel"));
                        });
                        io_.submit(std::move(job));
                    };
                    if (selected.version) dialog_->present("Replace existing file?", selected.path +
                        msg_id("\nThe exported range will replace its contents."), "Replace", start);
                    else start();
                    return;
                }
                if (copy && after == Transition::Nano) {
                    if (selected.version || selected.path == document_->path ||
                        (document_->unresolved && selected.path == document_->unresolved->target.path))
                        return status("Choose a new filename for the UTF-8 copy.", true);
                    Buffer fragment = buffer_;
                    utf8_copy_format(fragment);
                    auto view = text_->view_state();
                    tabs_.add(std::move(fragment));
                    auto *tab = window_.editor;
                    if (!tab || tab == this) return;
                    tab->text_->restore_view(view);
                    return tab->save_to(selected.path, after, false, &selected, false, nullptr, {}, bytes);
                }
                save_to(selected.path, after, copy, &selected, false, prepared ? &document_->unresolved->submitted : nullptr, {}, bytes);
            });
        }
        picker_->show();
    }

    void remember_recent(const FileJob &job, std::shared_ptr<const Document> approved) {
        auto recent = request(Operation::RenameRecent);
        recent->base = std::move(approved);
        recent->recent_source = job.recent_source;
        recent->inspection.change = job.skip_position ? DiskChange::Contents : DiskChange::Unchanged;
        recent->requested_at = job.requested_at;
        tabs_.submit_profile(std::move(recent));
    }

    void opened(FileJob &job) {
        bool reload = job.op == Operation::Reload;
        if (!job.error.empty()) {
            if (reload) {
                check_disk();
                notice(job.error);
                status("Reload failed. Buffer kept.", true);
            } else status(job.error, true);
            return;
        }
        SessionTab prior;
        if (reload && !document_->preview && document_->same_identity(job.document)) {
            prior.path = document_->path;
            prior.base = SessionBase::capture(*document_);
            bookmarks_.save(prior, buffer_.text);
        }
        install(std::move(job.document));
        const auto *view = job.reopen ? &job.reopen->view : job.view ? &*job.view : nullptr;
        if (job.reopen && job.reviewed) view = nullptr;
        if (job.reopen) {
            if (view) tabs_.restore_marks(*this, nullptr, view);
        } else if (job.view || reload) bookmarks_.restore(view ? *view : prior, *document_, buffer_.text);
        else if (!job.skip_position) tabs_.restore_marks(*this, job.recent_source ? &*job.recent_source : nullptr);
        if (view && !(job.view && job.reviewed)) apply_view(view->wrap, view->numbers);
        else if (!reload) apply_view(tabs_.preferences().wrap, tabs_.preferences().numbers);
        status(reload ? msg_id("Reloaded — ") + buffer_.format() : buffer_.format());
        if (document_->preview) {
            preview_status();
            if (job.start_line) start_position(job);
            else if (view && !job.reviewed && (view->line || view->column)) jump({view->line+1, view->column+1});
            else if (!reload && (job.entry.line || job.entry.column)) jump({job.entry.line+1, job.entry.column+1});
        } else if (view && !job.reviewed && view->selection) {
            if (!text_->restore_view(*view->selection)) text_->set_cursor(view->line, view->column);
        } else if (job.reopen && view) {
            text_->set_cursor(view->line, view->column);
        } else if (!reload && job.start_line) {
            start_position(job);
        } else if (!reload && !job.entry.path.empty()) {
            text_->set_cursor(job.entry.line, job.entry.column);
        }
        // Restoring a workspace isn't a new MRU visit; respect cleared history.
        // A repair keeps its newly published history entry across restarts.
        if (job.reopen && job.relocations.empty()) {
            auto consume = std::make_unique<FileJob>(Operation::ConsumeClosed, 0, 0);
            consume->closed_id = job.reopen->id;
            consume->reopen = job.reopen;
            tabs_.submit_profile(std::move(consume));
        }
        if (job.recent_source) {
            if (job.inspection.change != DiskChange::Replaced) remember_recent(job, document_);
        } else if (!job.view) remember_position(reload ? Operation::UpdateVersion : Operation::Remember, nullptr, &job);
        tabs_.checkpoint();
        std::printf("[SzpontEdit] Document opened\n");
    }

    const SaveIssue *space_issue() const {
        return paused_save_ ? &paused_save_->issue : manifest_issue_ ? &*manifest_issue_ : nullptr;
    }

    std::string space_title() const {
        auto &issue = *space_issue();
        const bool pl = polish();
        std::string title = issue.cause == EROFS ? (pl ? "Tylko odczyt" : "Read-only") :
            issue.protected_destination() ? (pl ? "Brak uprawnień" : "Access denied") :
            issue.cause == ENOSPC ? (pl ? "Brak miejsca" : "Disk full") :
            issue.exhausted() ? (pl ? "Limit miejsca" : "Quota exceeded") : (pl ? "Błąd zapisu" : "Write error");
        if (issue.publication == PublicationState::Durable)
            return title + (pl ? " · zapisano, pozostał dziennik · " : " · saved, queue pending · ");
        if (issue.publication == PublicationState::SyncPending)
            return title + (pl ? " · opublikowano, pozostała synchronizacja · " : " · published, sync only · ");
        switch (issue.phase) {
        case SavePhase::FileSync: title += pl ? " · synchronizacja pliku" : " · file sync"; break;
        case SavePhase::PrepareSync: title += pl ? " · synchronizacja przed publikacją" : " · pre-publication sync"; break;
        case SavePhase::Recovery: title += pl ? " · szkic" : " · recovery"; break;
        case SavePhase::Archive: title += pl ? " · historia wersji" : " · version history"; break;
        case SavePhase::Batch: title += pl ? " · kolejka" : " · save queue"; break;
        default: break;
        }
        if (issue.publication == PublicationState::Uncertain)
            return title + (pl ? " · sprawdź publikację · " : " · publication uncertain · ");
        if (issue.publication == PublicationState::Prepared)
            return title + (pl ? " · przygotowano, ponów zapis · " : " · prepared, retry save · ");
        return title + (pl ? " · nie opublikowano · " : " · unpublished · ");
    }

    void show_space() {
        auto &issue = *space_issue();
        bool sync = issue.publication == PublicationState::SyncPending;
        space_folder_->set_visible(issue.volume.filesystem != 0);
        space_check_->set_visible(issue.volume.filesystem != 0);
        space_copy_->set_visible(bool(paused_save_));
        space_resume_->set_visible(manifest_issue_ || sync || !issue.protected_destination());
        space_resume_->set_text(manifest_issue_ ? "Retry queue" :
                                sync ? "Retry sync" : "Resume save");
        space_hide_->set_visible(true);
        arrange(bounds());
        check_space();
    }

    void show_manifest(const SaveIssue &issue) {
        if (paused_save_) return;
        manifest_issue_ = issue;
        show_space();
    }

    void clear_space() {
        ++space_serial_;
        paused_save_.reset();
        manifest_issue_.reset();
        space_after_ = {};
        for (auto &button : {space_folder_, space_check_, space_resume_, space_copy_, space_hide_}) button->set_visible(false);
        arrange(bounds());
        update();
    }

    void check_space() {
        if (!space_issue() || saving_ || closing_) return;
        auto check = request(Operation::CheckSpace);
        check->issue = *space_issue();
        check->watch_serial = ++space_serial_;
        space_message_ = "Checking…";
        update();
        io_.submit(std::move(check));
    }

    void pause_save(std::shared_ptr<FileJob> job, PendingTransition pending) {
        if (pending.action == Transition::Batch) tabs_.save_result(*job);
        if (job->automatic) tabs_.autosave_result(*job, {});
        cancel_autosave();
        autosave_paused_ = true;
        if (!job->rescue && (job->document.unresolved || job->result == StoreResult::SyncPending)) {
            auto live = std::make_shared<Document>(*document_);
            live->unresolved = job->document.unresolved;
            live->sync_pending = job->document.sync_pending;
            live->publication_barrier = job->document.publication_barrier;
            document_ = std::move(live);
            title();
        }
        if (dirty()) schedule_recovery();
        if (job->revision != revision_ || (job->rescue && paused_save_ && !job->copy_intent))
            return status(message_part(job->error) + msg_id(" · Local changes kept."), true);
        job->base = document_;
        job->document = {};
        job->batch.reset(); // Only the live queue can grant a new batch token.
        manifest_issue_.reset();
        paused_save_ = std::move(job);
        // A later retry must never reopen a cancelled close or nano handoff.
        space_after_ = pending.action == Transition::Batch ? pending : PendingTransition{};
        status(msg_id("Save paused · ") + display_path(paused_save_->path), true);
        show_space();
    }

    void retry_save() {
        if (saving_ || closing_ || modal() || window_.editor != this) return;
        if (manifest_issue_) return tabs_.retry_manifest();
        if (!paused_save_) return;
        auto &job = *paused_save_;
        if (job.base != document_ || job.revision != revision_ || job.store != recovery_) {
            clear_space();
            return status("Document changed. Save again to review the current revision.", true);
        }
        if (job.issue.protected_destination() && job.issue.publication != PublicationState::SyncPending)
            return choose_file(PickerMode::SpaceCopy);
        job.generation = ++generation_;
        if (space_after_.action == Transition::Batch && !tabs_.resume_space(job))
            return status("Queue changed. Resume from Save All.", true);
        job.automatic = false;
        job.resuming = true;
        job.batch_error.clear();
        pending_ = space_after_;
        auto retry = std::make_unique<FileJob>(std::move(job));
        clear_space();
        saving_ = true;
        cancel_autosave();
        status("Checking destination and publication…");
        io_.submit(std::move(retry));
    }

    void save_document(bool choose, Transition after = Transition::Idle) {
        if (closing_ || modal()) return;
        if (!choose && !saving_ && paused_save_ && after == Transition::Idle && !paused_save_->rescue &&
            (space_after_.action == Transition::Idle || space_after_.action == Transition::Batch)) return retry_save();
        if (document_->preview) {
            if (!choose) return status("Read-only preview. Use Export (Ctrl+Shift+S) for a range.");
            if (saving_) return;
            if (measuring_) cancel_export();
            cancel_page();
            auto view = text_->view_state();
            auto first = mark_ ? mark_->position : preview_position(view.anchor);
            auto last = preview_position(view.cursor);
            if (last < first) std::swap(first, last);
            show_go(true, true);
            destination_->set_text(coordinates(first) + "-" + (first == last ? "" : coordinates(last)));
            return status("Range: line:column-line:column · End excluded · e.g. 1:1-5000:1");
        }
        if (saving_) {
            if (!choose && pending_.action != Transition::Batch) {
                repeat_save_ = request(Operation::Save);
                repeat_save_->buffer = buffer_;
            }
            status("Save in progress…");
            return;
        }
        const auto &intent = document_->unresolved;
        if (!choose && after != Transition::Batch && document_->recovered && !document_->publication_barrier &&
            intent && intent->splits_link()) {
            if (buffer_.text != intent->submitted.text || buffer_.metadata() != intent->submitted.metadata())
                return status("Prepared revision differs. Use Save as to keep your edits.", true);
            const auto &target = intent->target;
            return dialog_->present("Save this name independently?",
                std::to_string(target.expected.st_nlink) + msg_id(" hard links: ") + display_path(target.path) +
                msg_id("\nOnly this name changes. Others keep the disk contents."), msg_id("Split and save"),
                [this, after, base = document_, revision = revision_, generation = generation_]() {
                    if (document_ != base || revision_ != revision || generation_ != generation || saving_)
                        return status("Document changed. Review again.", true);
                    save_to(base->unresolved->target.path, after, false, nullptr, false, nullptr, {}, {}, true);
                });
        }
        if (!choose && intent) save_to(intent->target.path, after);
        else if (choose || document_->path.empty()) choose_file(document_->unresolved ? PickerMode::Copy : PickerMode::Save, after);
        else save_to(document_->path, after);
    }

    void recreate() {
        if (closing_ || saving_ || modal() || !document_->can_recreate(observed_)) return;
        // Even a previously clean buffer may now be the only remaining copy.
        kept_local_ = true;
        title();
        cancel_recovery();
        publish();
        save_to(document_->path, Transition::Idle, false, nullptr, false, nullptr, observed_);
    }

    void save_to(const std::string &destination, Transition after, bool copy = false,
                 const FilePicker::SaveTarget *selection = nullptr, bool automatic = false, const Buffer *submission = nullptr,
                 std::optional<Inspection> external = {}, std::optional<uint64_t> bytes = {}, bool confirm_prepared_split = false) {
        ++generation_;
        auto job = request(Operation::Save);
        job->copy = copy;
        job->confirm_prepared_split = confirm_prepared_split;
        if (confirm_prepared_split) guard_picker_save(*job, document_->unresolved->contents.size());
        if (selection) {
            job->selection = *selection;
            guard_picker_save(*job, bytes);
        }
        const bool alternate = after == Transition::Batch && copy && selection && space_after_.action == Transition::Batch;
        if (alternate) job->batch_index = paused_save_->batch_index;
        if (after == Transition::Batch && !(alternate ? tabs_.resume_space(*job) : tabs_.bind_save(*job)))
            return status("Save request expired. Buffer kept.", true);
        job->path = destination;
        job->buffer = submission ? *submission : buffer_;
        if (alternate) clear_space();
        job->external = external;
        job->recreate = external && external->change == DiskChange::Deleted && !copy;
        if (external && copy) job->rescue = true;
        job->nano = after == Transition::Nano;
        job->calc = after == Transition::Calc;
        if (job->calc && copy) utf8_copy_format(job->buffer);
        job->automatic = automatic;
        cancel_autosave();
        if (automatic) autosave_state_ = "saving";
        may_confirm_ = destination != document_->path;
        pending_ = {after, revision_};
        saving_ = true;
        status(automatic ? "Autosaving…" : "Saving…");
        io_.submit(std::move(job));
    }

    void saved(std::shared_ptr<FileJob> job) {
        saving_ = false;
        may_confirm_ = false;
        // Only this save chain owns the continuation. Cancellation, conflict
        // or a failed directory sync must never arm a later unrelated save.
        auto pending = std::exchange(pending_, PendingTransition{});
        auto again = std::move(repeat_save_);
        if (job->generation != generation_ || job->base != document_) return;
        if (!job->rescue && paused_save_) clear_space();
        if (job->target && job->issue.recoverable() && job->result != StoreResult::Saved &&
            (job->issue.cause || job->result == StoreResult::SyncPending))
            return pause_save(std::move(job), pending);
        if (job->detached_intent) {
            document_ = std::make_shared<Document>(std::move(job->document));
            title();
        }
        if (job->rescue) {
            if (pending.action == Transition::Batch) tabs_.save_result(*job);
            if (dirty()) schedule_recovery();
            if (!job->batch_error.empty()) return status(msg_id("Copy saved · ") + message_part(job->batch_error) + msg_id(" · Retry queue"), true);
            if (job->result == StoreResult::Saved && pending.action == Transition::Calc && job->calc && job->copy_intent) {
                if (job->owner != id_ || pending.revision != revision_ || job->revision != revision_ || closing_)
                    return status("Document changed. Start the import again.", true);
                const auto &copy = *job->copy_intent;
                return launch_calc({copy.target.path, copy.staged, copy.target.parent});
            }
            if (job->result == StoreResult::Saved) return status("Independent copy saved. Original tab kept.");
            return status(job->error, true);
        }
        if (job->automatic && job->result != StoreResult::Saved) tabs_.autosave_result(*job, {});
        if (!job->confirm) {
            // Only a durable manual save or a fresh install can lift a failure.
            autosave_paused_ = job->result != StoreResult::Saved;
            autosave_state_ = autosave_paused_ ? "paused" : job->automatic ? "saved" : "idle";
            if (autosave_paused_) cancel_autosave();
        }
        // A batch tracks the submitted revision even if typing continued.
        // A close, in contrast, requires approval of the live revision.
        if (pending.action == Transition::Batch && !job->confirm) {
            tabs_.save_result(*job);
            pending = {};
        } else if (pending.revision != revision_) pending = {};
        if (job->result == StoreResult::Unrepresentable) return offer_utf8(job);
        if (job->confirm) {
            if (!current(*job)) return status("Document changed. Save again.", true);
            awaiting_replace_ = true;
            status("Waiting for replacement confirmation");
            dialog_->present("Replace the existing file?", "Saving here will replace the previous contents.",
                             "Replace file", [this, job, pending]() {
                if (!current(*job)) return status("Document changed. Save again.", true);
                pending_ = pending;
                saving_ = true;
                job->confirm = false;
                status("Saving…");
                io_.submit(std::make_unique<FileJob>(std::move(*job)));
            });
            std::printf("[SzpontEdit] Awaiting replacement confirmation\n");
            return;
        }
        // Advance only the disk baseline. Never install the submitted text
        // into the widget: undo history and intervening edits belong to it.
        if (job->result == StoreResult::Saved || job->result == StoreResult::SyncPending ||
            job->result == StoreResult::SyncedEarlier) {
            if (job->document.path != document_->path) remember_position();
            conflict_.reset();
            document_ = std::make_shared<Document>(std::move(job->document));
            if (job->automatic && job->result == StoreResult::Saved) tabs_.autosave_result(*job, document_);
            reconcile_format();
            monitor_document();
            const auto &intent = job->base->unresolved;
            bool split = job->split_link || (intent && intent->splits_link());
            bool recreated = job->recreate || (intent && intent->recreates());
            if (split) tabs_.link_split(id_, intent ? intent->target : *job->target);
            title();
            cancel_recovery();
            if (dirty()) publish();
            if (job->result == StoreResult::Saved) {
                if (job->revision == revision_ && !dirty()) tabs_.positions_saved(id_, *job, document_);
                tabs_.checkpoint();
                remember_position(job->base->path == document_->path ? Operation::UpdateVersion : Operation::Remember,
                                  job->revision == revision_ ? nullptr : &job->entry, job.get());
                if (pending.action == Transition::Calc) {
                    if (!job->calc || job->owner != id_ || job->revision != revision_ || dirty() || closing_ || !job->batch_error.empty())
                        return status("Document changed. Start the import again.", true);
                    retire_session();
                    return launch_calc({document_->path, document_->version, document_->parent});
                }
                if (pending.action != Transition::Idle && job->revision == revision_ && !dirty()) {
                    if (pending.action == Transition::Window || pending.action == Transition::Nano) retire_session();
                    status("Saved");
                    return perform(pending.action);
                }
                if (!dirty() && job->batch_error.empty()) retire_session();
                if (!job->batch_error.empty()) return status(message_part(job->batch_error) + msg_id(". File saved; draft kept."), true);
                if (again && again->revision != job->revision && document_->dirty(again->buffer)) {
                    again->base = document_;
                    again->store = recovery_;
                    again->path = document_->path;
                    pending_ = pending;
                    saving_ = true;
                    status("Saving…");
                    io_.submit(std::move(again));
                    return;
                }
                if (pending.action != Transition::Idle && dirty()) return transition(pending.action);
                schedule_autosave();
                status(dirty() ? "Earlier revision saved. New edits are unsaved." : split ? "Independent copy saved. Other links unchanged." :
                       recreated ? "File recreated" : job->automatic ? "Autosaved" : "Saved");
            } else {
                status(job->error, job->result != StoreResult::SyncedEarlier);
                if (pending.action == Transition::Window || pending.action == Transition::Close)
                    return transition(pending.action);
            }
        } else {
            if (job->result == StoreResult::InspectPending || job->result == StoreResult::NotPublished) {
                // An attempted overwrite may have used a private reviewed
                // baseline. Keep the live baseline until publication is proven.
                auto previous = std::make_shared<Document>(*document_);
                previous->unresolved = job->document.unresolved;
                document_ = std::move(previous);
                title();
                cancel_recovery();
                if (dirty()) publish();
                if (document_->unresolved) notice("Publication uncertain. Retry Save or save a copy.", job->path == document_->path);
                else notice({});
                status(job->error, true);
                if (pending.action == Transition::Window || pending.action == Transition::Close)
                    return transition(pending.action);
            } else if (job->result == StoreResult::MultipleLinks) {
                notice("Hard links: review (F7) to save independently under this name.");
                status(job->error, true);
            } else if (job->result == StoreResult::Conflict) {
                if (job->path == document_->path && document_->can_recreate(observed_))
                    notice("File missing. Choose Recreate or save a copy.");
                else if (job->path == document_->path) notice("Save conflict. Review changes (F7).");
                else notice("Destination changed. Choose another name.", false);
                status(msg_id("Save conflict: ") + message_part(job->error), true);
                if (job->resuming && job->path == document_->path && !document_->unresolved && is_visible()) compare();
                else if (job->resuming && job->compare_source && is_visible()) compare_document(0, &*job->compare_source);
            } else status(job->error, true);
            if (dirty() && job->result != StoreResult::InspectPending && job->result != StoreResult::NotPublished)
                schedule_recovery();
            check_disk();
        }
        if (!job->automatic) focus_editor();
    }

    static constexpr auto position_error = "Line or column outside the document.";

    PreviewPosition preview_position(size_t offset) const {
        const auto &at = document_->preview->first;
        size_t line = at.line, column = at.column;
        for (size_t i = 0; i < offset && i < buffer_.text.size(); i = Utf8::next_grapheme(buffer_.text, i)) {
            if (buffer_.text[i] == '\n') { ++line; column = 0; }
            else column += buffer_.text[i] == '\t' ? 4 - column % 4 : 1;
        }
        return {line, column};
    }

    static std::string coordinates(PreviewPosition p) {
        return std::to_string(p.first + 1) + ":" + std::to_string(p.second + 1);
    }

    void cancel_export() {
        auto running = RangeExport::Running;
        if (exporting_) exporting_->state.compare_exchange_strong(running, RangeExport::Cancelled);
    }

    void preview_status() {
        const auto &p = *document_->preview;
        status(msg_id("Read-only · Page ") + std::to_string(p.first.number+1) + " · " + encoding_name(buffer_.encoding) +
               (mark_ ? msg_id(" · Mark ") + coordinates(mark_->position) : msg_id(" · F7 mark")) +
               msg_id(" · Ctrl+E edit selection or page · Ctrl+Shift+S export · Ctrl+PgUp/PgDn"));
    }

    void edit_fragment() {
        if (!document_->preview || saving_ || closing_ || modal()) return;
        if (observed_.change != DiskChange::Unchanged) return status("Source changed. Reload (Ctrl+R).", true);
        const auto &page = *document_->preview;
        auto view = text_->view_state();
        size_t first = mark_ ? mark_->logical : page.first.logical + view.anchor;
        size_t end = page.first.logical + view.cursor;
        if (first == end) {
            first = page.first.logical;
            end = page.next.logical; // A search hit may have appended a lookahead page.
        }
        if (first > end) std::swap(first, end);
        cancel_page();
        ++generation_;
        auto job = request(Operation::EditRange);
        job->anchor = first;
        job->cursor = end;
        job->cancelled = page_cancel_ = std::make_shared<std::atomic_bool>(false);
        status("Preparing editable copy… · Esc to cancel");
        io_.submit(std::move(job));
    }

    void cancel_page() {
        if (page_cancel_) page_cancel_->store(true);
        page_cancel_.reset();
    }

    void page(bool backwards, Position target = {}, bool search = false) {
        if (saving_ || modal() || closing_) return;
        if (observed_.change != DiskChange::Unchanged) return status("Source changed. Reload (Ctrl+R).", true);
        if (search && query_->text().size() > 4096) return status("Search exceeds 4096 bytes.", true);
        ++generation_;
        auto job = request(Operation::Page);
        cancel_page();
        job->cancelled = page_cancel_ = std::make_shared<std::atomic_bool>(false);
        job->backwards = backwards;
        job->start_line = target.line;
        job->start_column = target.column;
        if (search) {
            auto view = text_->view_state();
            job->cursor = backwards ? std::min(view.anchor, view.cursor) : std::max(view.anchor, view.cursor);
            auto literal = std::make_shared<RegexSearch>(query_->text(), match_case_, true);
            job->find = [literal](const auto &text, size_t start, size_t end, auto &hits) {
                literal->index(text, start, end, hits, text.size());
            };
        }
        status(search ? "Searching file… Esc to cancel" : "Reading page… Esc to cancel");
        io_.submit(std::move(job));
    }

    bool jump(Position target) {
        if (document_->preview) { page(false, target); return true; }
        return text_->set_cursor(target.line - 1, target.column - 1);
    }

    void start_position(const FileJob &job) {
        if (!positions_.empty()) return visit_position(0);
        if (!jump({job.start_line, job.start_column})) status(position_error, true);
    }

    void select_report_hit(const Position &target, size_t offset) {
        const auto &hit = target.report->records[target.record];
        std::string_view text = text_->text();
        const size_t end = offset + hit.match.size();
        if (offset > text.size() || text.substr(offset, hit.match.size()) != hit.match ||
            !Utf8::grapheme_boundary(text, offset) || !Utf8::grapheme_boundary(text, end))
            return status("Cannot select this match safely.", true);
        // Reveal the start, then preserve that viewport when selecting the
        // exact range. Keep the caret at the reported start, not at its end.
        const size_t line = std::count(text.begin(), text.begin() + offset, '\n');
        size_t column = 0;
        for (size_t i = offset ? text.rfind('\n', offset - 1) + 1 : 0; i < offset; i = Utf8::next_grapheme(text, i))
            column += text[i] == '\t' ? 4 - column % 4 : 1;
        if (!text_->set_cursor(line, column)) return status(position_error, true);
        auto view = text_->view_state();
        view.anchor = end;
        view.cursor = offset;
        text_->restore_view(view);
        status(dirty() ? "Position in local edits" : "Collection position");
    }

    void choose_report_hit(Position target, size_t from = 0) {
        auto match = target.report->records[target.record].match;
        std::string_view text = text_->text();
        auto offset = match.empty() ? text.npos : text.find(match, from);
        if (offset == text.npos) return status("Match no longer present. Selection kept.", true);
        const auto generation = generation_, revision = revision_;
        auto current = [this, generation, revision]() {
            return generation_ == generation && revision_ == revision;
        };
        auto next = text.find(match, offset + 1);
        auto line = std::count(text.begin(), text.begin() + offset, '\n') + 1;
        auto start = offset ? text.rfind('\n', offset - 1) + 1 : 0;
        size_t column = 0;
        for (size_t i = start; i < offset; i = Utf8::next_grapheme(text, i))
            column += text[i] == '\t' ? 4 - column % 4 : 1;
        auto left = std::max(start, offset > 48 ? offset - 48 : 0UL);
        while (left < offset && (text[left] & 0xc0) == 0x80) ++left;
        auto right = std::min({text.size(), text.find('\n', offset), offset + 96});
        while (right < text.size() && (text[right] & 0xc0) == 0x80) --right;
        auto excerpt = display_path(text.substr(left, offset - left)) + "⟶" + display_path(text.substr(offset, right - offset));
        std::function<void()> advance;
        if (next != text.npos || from) advance = [this, current, target, next]() {
            if (current()) choose_report_hit(target, next == std::string::npos ? 0 : next);
            else status("Document changed. Try again.", true);
        };
        dialog_->present("Match context changed", msg_id("Choose occurrence: ") + std::to_string(line) + ":" +
            std::to_string(column + 1) + "\n" + excerpt,
            "Go to", [this, current, target, offset]() {
                if (current()) select_report_hit(target, offset);
                else status("Document changed. Try again.", true);
            }, "Next", std::move(advance));
    }

    void visit_position(size_t index) {
        position_index_ = index;
        const auto target = positions_[index];
        if (target.report) {
            if (document_->preview) return status("Cannot verify matches in a paged preview.", true);
            auto offset = verified_match(target, text_->text());
            if (offset == std::string::npos) return choose_report_hit(target);
            return select_report_hit(target, offset);
        }
        // Resolve against the current decoded buffer, including local edits.
        // TextArea leaves the cursor and selection untouched on failure.
        if (!jump(target))
            status(msg_id("Stale position ") + std::to_string(target.line) + ":" + std::to_string(target.column), true);
        else if (!document_->preview)
            status(dirty() ? "Position in local edits" : "Collection position");
    }

    void go_visible(bool showing) {
        destination_->set_visible(showing);
        go_->set_visible(showing);
        cancel_go_->set_visible(showing);
    }

    void show_go(bool showing, bool range = false) {
        if (showing && (!destination_->is_visible() || range_input_ != range)) destination_->clear();
        range_input_ = range;
        go_->set_text(range ? "Export…" : "Go to");
        destination_->set_placeholder(range ? "Start-end, e.g. 1:1-5000:1" : "Line or line:column (e.g. 12:4)");
        go_visible(showing);
        arrange(bounds());
        if (showing) destination_->set_focus();
        else {
            go_error_.clear();
            focus_editor();
        }
        update();
    }

    void submit_go() {
        if (modal() || closing_) return;
        if (range_input_) {
            const auto input = destination_->text();
            auto dash = input.find('-');
            Position a, b;
            if (dash == input.npos || !parse_position(input.substr(0, dash), a) || !parse_position(input.substr(dash+1), b) ||
                PreviewPosition{a.line, a.column} >= PreviewPosition{b.line, b.column}) {
                go_error_ = "Enter start-end in ascending order, e.g. 1:1-5000:1.";
                update(status_rect_);
                return destination_->set_focus();
            }
            auto range = std::make_shared<RangeExport>();
            range->first = {a.line-1, a.column-1};
            range->end = {b.line-1, b.column-1};
            show_go(false);
            auto choose = [this, range]() { choose_file(PickerMode::Copy, Transition::Idle, range); };
            if (buffer_.encoding == Encoding::Utf8) return choose();
            return dialog_->present(msg_id("Export ") + input, "Keep original line endings. Choose output encoding:",
                encoding_name(buffer_.encoding), choose, "UTF-8", [range, choose]() { range->utf8 = true; choose(); });
        }
        Position target;
        if (!parse_position(destination_->text(), target))
            go_error_ = "Enter a positive line or line:column, e.g. 12:4.";
        else if (jump(target)) return show_go(false);
        else go_error_ = position_error;
        update(status_rect_);
        destination_->set_focus();
    }

    void search_visible(bool showing) {
        query_->set_visible(showing);
        replacement_->set_visible(showing);
        for (auto &button : {previous_, next_, case_, regex_, selection_, all_tabs_, replace_, replace_all_})
            button->set_visible(showing);
    }

    void show_search(bool showing) {
        search_visible(showing);
        if (!showing) {
            expression_.reset();
            text_->set_search({}, match_case_);
            text_->limit_to_selection(false);
            selection_->set_accent(false);
        } else refresh_search();
        arrange(bounds());
        if (showing) query_->set_focus();
        else focus_editor();
        update();
    }

    void refresh_search() {
        if (document_->preview) { update(count_rect_); return; }
        if (across_) {
            expression_.reset();
            text_->set_search({}, match_case_);
            if (text_->selection_limited()) text_->limit_to_selection(false);
        } else if (regex_mode_) {
            expression_ = std::make_shared<RegexSearch>(query_->text(), match_case_);
            text_->set_match_index([search = expression_](const std::string &text, size_t start, size_t end,
                                                         std::vector<TextArea::Match> &hits) {
                search->index(text, start, end, hits);
            });
        } else {
            expression_.reset();
            text_->set_search(query_->text(), match_case_);
        }
        selection_->set_accent(text_->selection_limited());
        update(status_rect_);
        update(count_rect_);
    }

    void navigate(bool backwards) {
        if (query_->text().empty()) return query_->set_focus();
        if (document_->preview) return page(backwards, {}, true);
        if (across_) return tabs_.search_tabs(*this, false);
        if (expression_ && !expression_->error().empty()) return;
        if (text_->navigate_match(backwards)) status("Match found");
        else status("No match found.", true);
    }

    void replace(bool all) {
        if (document_->preview) return;
        if (modal() || closing_) return;
        if (query_->text().empty()) return query_->set_focus();
        if (across_) return tabs_.search_tabs(*this, true);
        if (expression_ && !expression_->error().empty()) return;
        if (!all && !text_->current_match()) {
            navigate(false);
            return;
        }
        if (saving_) return status("Wait for the save to finish.", true);
        TextArea::Replacement edit;
        size_t count = all ? text_->match_count() : 1;
        if (!count) return status("No match found.", true);
        if (expression_) {
            std::string error;
            size_t first = all ? 0 : text_->current_match() - 1;
            if (!expression_->prepare(buffer_, text_->matches().data() + first, count, replacement_->text(), edit, error))
                return status(error, true);
        }
        auto disk = document_->inspect();
        if (disk.change != DiskChange::Unchanged) {
            inspected(disk);
            return status("Review the disk version before replacing.", true);
        }
        if (expression_) {
            if (!text_->apply_replacement(std::move(edit), all)) return status("Invalid replacement.", true);
        } else count = text_->replace_matches(replacement_->text(), all);
        if (count == std::string::npos) status("Replacement exceeds the UTF-8 document limit.", true);
        else if (!count) status("No match found.", true);
        else status(msg_id("Replaced: ") + std::to_string(count));
    }

    EditorWindow &window_;
    EditorTabs &tabs_;
    const unsigned long id_;
    unsigned long approved_{}, approved_revision_{};
    std::shared_ptr<SzpontUI::Button> tab_{std::make_shared<SzpontUI::Button>()};
    Buffer buffer_;
    bool range_input_{};
    struct SelectionMark { PreviewPosition position; size_t logical; };
    std::optional<SelectionMark> mark_;
    std::shared_ptr<RangeExport> exporting_;
    TimerId export_timer_{};
    std::shared_ptr<std::atomic_bool> page_cancel_;
    std::optional<TextArea::ViewState> rejected_edit_;
    std::shared_ptr<Button> format_{std::make_shared<Button>(buffer_.format())};
    std::shared_ptr<Button> utf8_{std::make_shared<Button>("UTF-8")};
    std::shared_ptr<Button> bom_{std::make_shared<Button>("UTF-8 BOM")};
    std::shared_ptr<Button> le_{std::make_shared<Button>("UTF-16LE")};
    std::shared_ptr<Button> be_{std::make_shared<Button>("UTF-16BE")};
    std::shared_ptr<Button> windows_{std::make_shared<Button>("Windows-1250")};
    std::shared_ptr<Button> iso_{std::make_shared<Button>("ISO-8859-2")};
    std::shared_ptr<Button> formats_{std::make_shared<Button>("Convert tabs…")};
    std::shared_ptr<Button> reopen_as_{std::make_shared<Button>("Reopen as…")};
    std::shared_ptr<Button> unicode_{std::make_shared<Button>("Read Unicode")};
    std::shared_ptr<Button> lf_{std::make_shared<Button>("All to LF")};
    std::shared_ptr<Button> crlf_{std::make_shared<Button>("All to CRLF")};
    std::shared_ptr<Button> cr_{std::make_shared<Button>("All to CR")};
    std::shared_ptr<Button> new_{std::make_shared<Button>("New")};
    std::shared_ptr<Button> open_{std::make_shared<Button>("Open")};
    std::shared_ptr<Button> insert_{std::make_shared<Button>("Insert (Ctrl+I)")};
    std::shared_ptr<Button> recent_{std::make_shared<Button>("Recent (Ctrl+Shift+O)")};
    std::shared_ptr<Button> workspaces_{WorkspacePanel::button("Workspaces…")};
    std::shared_ptr<RecentPanel> recents_{std::make_shared<RecentPanel>()};
    std::shared_ptr<Button> reload_{std::make_shared<Button>("Reload")};
    std::shared_ptr<Button> keep_{std::make_shared<Button>("Keep buffer")};
    std::shared_ptr<Button> locate_{std::make_shared<Button>("Locate…")};
    std::shared_ptr<Button> recreate_{std::make_shared<Button>("Recreate")};
    std::shared_ptr<Button> compare_{std::make_shared<Button>("Review (F7)")};
    std::shared_ptr<Button> pair_{std::make_shared<Button>("Compare (Shift+F7)")};
    std::shared_ptr<Button> versions_{std::make_shared<Button>("Versions (F9)")};
    std::shared_ptr<ReviewPanel> review_{std::make_shared<ReviewPanel>()};
    std::shared_ptr<Button> copy_{std::make_shared<Button>("Save copy")};
    std::shared_ptr<Button> save_{std::make_shared<Button>("Save")};
    std::shared_ptr<Button> save_as_{std::make_shared<Button>("Save as")};
    std::shared_ptr<Button> move_{std::make_shared<Button>("Rename / Move…")};
    std::shared_ptr<Button> document_menu_{std::make_shared<Button>("Document…")};
    std::shared_ptr<Button> nano_{std::make_shared<Button>("Edit in nano")};
    struct NanoWatch {
        std::unique_ptr<FileJob> transfer;
        bool reading{};
        std::string path;
        file_version_t parent;
        pid_t launcher;
        int fd;
        bool started{}, finished{}, failed{}, lost{};
        std::string result;
        Inspection handled{};
        NanoWatch(const std::string &name, file_version_t dir, pid_t pid, int reader)
            : path(name), parent(dir), launcher(pid), fd(reader) {}
        NanoWatch(const NanoWatch &) = delete;
        void disconnect() { if (fd >= 0) close(std::exchange(fd, -1)); }
        ~NanoWatch() { disconnect(); }
    };
    std::optional<NanoWatch> nano_watch_;
    std::shared_ptr<Button> undo_{std::make_shared<Button>("Undo")};
    std::shared_ptr<Button> redo_{std::make_shared<Button>("Redo")};
    std::shared_ptr<Button> undo_group_{std::make_shared<Button>("Undo group")};
    std::shared_ptr<Button> redo_group_{std::make_shared<Button>("Redo group")};
    std::shared_ptr<Button> mark_button_{std::make_shared<Button>("Mark (Ctrl+F2)")};
    std::shared_ptr<Button> marks_button_{std::make_shared<Button>("Bookmarks…")};
    std::shared_ptr<Button> find_{std::make_shared<Button>("Find")};
    std::shared_ptr<Button> wrap_{std::make_shared<Button>("Wrap (F6)")};
    std::shared_ptr<Button> numbers_{std::make_shared<Button>("Lines (F8)")};
    std::shared_ptr<Button> indent_{std::make_shared<Button>("Indent…")};
    std::shared_ptr<Button> cleanup_{std::make_shared<Button>("Cleanup…")};
    std::shared_ptr<CleanupPanel> cleanup_panel_{std::make_shared<CleanupPanel>()};
    unsigned long cleanup_revision_{}, cleanup_generation_{};
    std::shared_ptr<Button> defaults_{std::make_shared<Button>("Defaults")};
    std::shared_ptr<Button> default_wrap_{std::make_shared<Button>()};
    std::shared_ptr<Button> default_numbers_{std::make_shared<Button>()};
    std::shared_ptr<Button> default_encoding_{std::make_shared<Button>()};
    std::shared_ptr<Button> default_ending_{std::make_shared<Button>()};
    std::shared_ptr<Button> reset_defaults_{std::make_shared<Button>("Reset")};
    std::shared_ptr<Button> autosave_{std::make_shared<Button>("Autosave: Off")};
    std::shared_ptr<TextBox> destination_{std::make_shared<TextBox>()};
    std::shared_ptr<Button> go_{std::make_shared<Button>("Go to")};
    std::shared_ptr<Button> cancel_go_{std::make_shared<Button>("Cancel")};
    std::shared_ptr<TextBox> query_{std::make_shared<TextBox>()};
    std::shared_ptr<TextBox> replacement_{std::make_shared<TextBox>()};
    std::shared_ptr<Button> previous_{std::make_shared<Button>("Previous")};
    std::shared_ptr<Button> next_{std::make_shared<Button>("Next")};
    std::shared_ptr<Button> case_{std::make_shared<Button>("Match case")};
    std::shared_ptr<Button> regex_{std::make_shared<Button>("Regex")};
    std::shared_ptr<RegexSearch> expression_;
    bool regex_mode_{false};
    std::shared_ptr<Button> selection_{std::make_shared<Button>("In selection")};
    std::shared_ptr<Button> all_tabs_{std::make_shared<Button>("All tabs")};
    bool across_{};
    std::shared_ptr<Button> replace_{std::make_shared<Button>("Replace")};
    std::shared_ptr<Button> replace_all_{std::make_shared<Button>("Replace all")};
    std::shared_ptr<TextArea> text_{std::make_shared<TextArea>()};
    std::shared_ptr<Widget> text_host_{std::make_shared<Widget>("EditorBuffer")};
    BufferHistory history_;
    Bookmarks bookmarks_;
    bool marks_managed_{};
    std::shared_ptr<DialogPanel> dialog_{std::make_shared<DialogPanel>()};
    std::shared_ptr<FilePicker> picker_;
    Rect status_rect_, notice_rect_, count_rect_;
    bool match_case_{false}, recovery_published_{false};
    DocumentIO &io_;
    std::shared_ptr<const Document> document_;
    std::shared_ptr<const ConflictReview> conflict_;
    bool keep_review_{};
    unsigned long generation_{0}, revision_{0}, closing_revision_{0};
    std::shared_ptr<std::atomic_bool> picker_revision_;
    std::unique_ptr<FileJob> pending_close_;
    std::unique_ptr<FileJob> deferred_;
    // Hold queued session prompts until the recovered tab's review is ready.
    unsigned long recovery_review_{};
    std::unique_ptr<FileJob> repeat_save_;
    std::shared_ptr<FileJob> paused_save_;
    std::optional<SaveIssue> manifest_issue_;
    PendingTransition space_after_;
    unsigned long space_serial_{};
    Rect space_rect_{};
    std::string space_message_;
    std::shared_ptr<Button> space_folder_{std::make_shared<Button>("Open folder")};
    std::shared_ptr<Button> space_check_{std::make_shared<Button>("Check space")};
    std::shared_ptr<Button> space_resume_{std::make_shared<Button>("Resume save")};
    std::shared_ptr<Button> space_copy_{std::make_shared<Button>("Save copy elsewhere…")};
    std::shared_ptr<Button> space_hide_{std::make_shared<Button>("Cancel")};
    PendingTransition pending_;
    unsigned long selected_check_{};
    TimerId position_timer_{};
    TimerId recent_timer_{};
    bool recent_pending_{};
    bool saving_{false}, may_confirm_{false}, awaiting_replace_{false}, closing_{false};
    std::shared_ptr<RecoveryStore> recovery_{std::make_shared<RecoveryStore>()};
    Inspection observed_;
    bool kept_local_{};
    std::optional<Inspection> kept_version_;
    std::string notice_, parent_, filename_;
    int watch_id_{-1}, move_watch_{-1};
    struct FolderWatch { std::string path; file_version_t id; int wd; };
    std::vector<FolderWatch> folders_;
    std::string lost_folder_;
    uint32_t folder_cookie_{};
    unsigned long watch_serial_{};
    uint32_t move_cookie_{};
    std::string move_name_, move_path_;
    file_version_t move_parent_{};
    TimerId poll_timer_{0}, batch_timer_{0};
    std::string status_, go_error_;
    std::vector<Position> positions_;
    size_t position_index_{};
    bool error_{false}, allow_close_{false};
    bool recovery_status_{}, recovery_notice_{};
    TimerId recovery_timer_{0};
    TimerId autosave_timer_{};
    bool autosave_paused_{};
    const char *autosave_state_{"idle"};
    std::optional<std::pair<unsigned long, Operation>> interactive_;
    std::optional<unsigned long> clipboard_generation_;
};

void EditorTabs::show_formats() {
    if (!ready_for_file_list() || !comparisons_.empty()) return;
    if (watch_fd_ >= 0) drain_events();
    for (auto &tab : tabs_) formats_->rows.emplace_back().owner = tab->id_;
    add_child(formats_);
    formats_->set_visible(true);
    arrange(bounds());
    window_.set_focus_scope(formats_.get());
    scan_formats();
}

void EditorTabs::scan_formats(size_t first) {
    auto scan = std::make_shared<FormatScan>();
    scan->encoding = formats_->encoding;
    scan->ending = formats_->ending;
    // Bound outstanding snapshots even for windows with hundreds of tabs.
    size_t bytes = 0;
    for (size_t i = first; i < formats_->rows.size() && bytes < 8 * 1024 * 1024; ++i) {
        auto &old = formats_->rows[i];
        auto &input = scan->inputs.emplace_back();
        input.index = i;
        auto &row = input.row;
        row.owner = old.owner;
        row.included = old.included;
        auto *tab = source(row.owner);
        if (!tab) { row.problem = "Tab closed."; continue; }
        row.generation = tab->generation_;
        row.revision = tab->revision_;
        row.watch = tab->watch_serial_;
        row.base = tab->document_;
        row.label = row.base->path.empty() ? msg_id("Untitled #") + std::to_string(row.owner) : display_path(row.base->path);
        if (row.base->preview) row.problem = "Read-only preview.";
        else if (row.base->unresolved || row.base->sync_pending || tab->nano_watch_ || tab->saving_ || tab->closing_)
            row.problem = "Finish the pending save or nano session first.";
        else if (tab->move_cookie_ || tab->conflict_) row.problem = "Disk changed. Review with Ctrl+F7.";
        else {
            input.snapshot = tab->buffer_;
            bytes += input.snapshot.text.size() + input.snapshot.endings.size();
        }
    }
    formats_->pending = scan;
    if (!first) formats_->refresh();
    auto job = std::make_unique<FileJob>(Operation::SearchTabs, 0, 0);
    job->search = std::move(scan);
    io_.submit(std::move(job));
}

void EditorTabs::scanned_formats(FormatScan &scan) {
    if (formats_->pending.get() != &scan) return;
    size_t next = 0;
    for (auto &input : scan.inputs) {
        formats_->rows[input.index] = std::move(input.row);
        next = input.index + 1;
    }
    if (next < formats_->rows.size()) return scan_formats(next);
    formats_->pending.reset();
    formats_->refresh();
}

void EditorTabs::finish_formats(bool apply, bool save) {
    if (!reviewing_formats() || (apply && formats_->pending)) return;
    if (apply) {
        bool stale = false;
        for (auto &row : formats_->rows) {
            if (!row.included || !row.problem.empty()) continue;
            if (row.base->inspect().change != DiskChange::Unchanged) {
                row.problem = "Disk changed. Review with Ctrl+F7.";
                stale = true;
            }
        }
        // Also catch notifications that arrived while inspecting later files.
        const bool drained = watch_fd_ < 0 || drain_events();
        for (auto &row : formats_->rows) {
            if (!row.included || !row.problem.empty()) continue;
            auto *tab = source(row.owner);
            if (!drained || !tab || tab->generation_ != row.generation || tab->revision_ != row.revision ||
                tab->watch_serial_ != row.watch || tab->document_ != row.base || tab->closing_ || tab->saving_ ||
                tab->nano_watch_ || tab->move_cookie_ || tab->conflict_ || tab->deferred_ ||
                (tab->interactive_ && tab->interactive_->first == tab->generation_)) {
                row.problem = "Changed since preview. Recheck.";
                stale = true;
            }
        }
        if (stale) return formats_->refresh();
    }
    formats_->pending.reset();
    auto rows = std::exchange(formats_->rows, {});
    window_.set_focus_scope(nullptr);
    formats_->set_visible(false);
    remove_child(formats_);
    window_.editor->focus_editor();
    if (!apply) return retry_dispatch();
    size_t changed = 0;
    for (const auto &row : rows) {
        if (!row.included || !row.problem.empty()) continue;
        auto *tab = source(row.owner);
        tab->commit_format(formats_->encoding.value_or(tab->buffer_.encoding), formats_->ending);
        if (tab->revision_ != row.revision) {
            ++changed;
            tab->cancel_autosave();
            tab->autosave_paused_ = true;
            if (tab->dirty()) {
                tab->cancel_recovery();
                tab->schedule_recovery(0);
            }
        }
        if (save && tab->dirty()) saves_.push_back({tab->id_, tab->generation_, tab->revision_, tab->document_});
    }
    checkpoint();
    if (save && !saves_.empty()) return start_saves();
    window_.editor->status(msg_id("Converted tabs: ") + std::to_string(changed));
    retry_dispatch();
}

DiskReview::Row EditorTabs::disk_row(const Editor &tab) const {
    return {tab.id_, tab.generation_, tab.revision_, tab.watch_serial_, tab.document_, tab.observed_,
            tab.dirty(), bool(tab.kept_version_)};
}

void EditorTabs::refresh_disk() {
    if (!reviewing_disk()) return;
    bool changed = false;
    for (auto &row : disk_->rows) {
        auto *tab = source(row.owner);
        if (!tab) continue;
        auto now = disk_row(*tab);
        if (row.matches(now)) continue;
        row = std::move(now);
        changed = true;
    }
    if (changed) disk_->refresh();
}

void EditorTabs::show_disk() {
    if (!ready_for_file_list() || !comparisons_.empty()) return;
    if (watch_fd_ >= 0) drain_events();
    for (auto &tab : tabs_) {
        if (tab->document_->path.empty()) continue;
        disk_->rows.push_back(disk_row(*tab));
        tab->check_disk();
    }
    add_child(disk_);
    disk_->set_visible(true);
    arrange(bounds());
    window_.set_focus_scope(disk_.get());
    disk_->refresh();
    disk_->list->set_focus();
}

void EditorTabs::finish_disk(bool apply) {
    if (!reviewing_disk() || disk_->picking()) return;
    window_.set_focus_scope(nullptr);
    disk_->set_visible(false);
    remove_child(disk_);
    window_.editor->focus_editor();
    auto rows = std::exchange(disk_->rows, {});
    if (!apply) return retry_dispatch();
    if (watch_fd_ >= 0) drain_events();
    for (auto &row : rows) {
        if (row.action == DiskReview::Skip) continue;
        auto *tab = source(row.owner);
        if (!tab) continue;
        if (!row.matches(disk_row(*tab)) || !row.allows(row.action) || tab->saving_ || tab->closing_) {
            tab->status("Review expired. Buffer kept (Ctrl+F7).", true);
            continue;
        }
        if (row.action == DiskReview::Compare || row.action == DiskReview::Merge) {
            comparisons_.push_back(std::move(row));
            continue;
        }
        if (row.action == DiskReview::Recreate) {
            tab->recreate();
            continue;
        }
        if (row.action == DiskReview::Copy) {
            if (!row.target || row.target->version || std::any_of(tabs_.begin(), tabs_.end(), [&](const auto &other) {
                    return other->document_->path == row.target->path;
                })) tab->status("Choose a new copy name outside the open documents.", true);
            else tab->save_to(row.target->path, Editor::Transition::Idle, true, &*row.target, false, nullptr, row.disk, row.approved_bytes);
            continue;
        }
        ++tab->generation_;
        auto job = tab->request(row.action == DiskReview::Keep ? Operation::Inspect : Operation::Reload);
        job->external = row.disk;
        job->watch_serial = row.watch;
        job->path = row.base->path;
        if (job->op == Operation::Reload)
            job->picked = FilePicker::OpenFile{job->path, row.disk.version, row.base->parent};
        tab->status("Checking disk version…");
        io_.submit(std::move(job));
    }
    dispatch();
}

void EditorTabs::toggle_bookmark() {
    if (blocked()) return;
    auto &tab = *window_.editor;
    if (tab.document_->preview) return tab.status("Bookmarks require an editable document.");
    auto at = tab.text_->view_state().cursor;
    if (!tab.bookmarks_.toggle(at)) return tab.status("Limit: 32 bookmarks per document.", true);
    marks_active_ = tab.marks_managed_ = true;
    auto positions = tab.bookmarks_.positions();
    bool added = std::binary_search(positions.begin(), positions.end(), at);
    if (results_ && (results_->bookmarks || results_->mixed)) show_results(false);
    checkpoint();
    tab.focus_editor();
    tab.status(msg_id(added ? "Bookmark added" : "Bookmark removed") +
               msg_id(" · F2: next · Shift+F2: previous · Ctrl+Shift+F2: list"));
}

void EditorTabs::bookmarks(int direction, bool append) {
    if (blocked()) return;
    auto &editor = *window_.editor;
    if (searching_) return editor.status("Wait for the current search to finish.");
    if (append && (!results_ || results_->preview || results_->bookmarks || results_->mixed)) return;
    auto plan = append ? results_ : std::make_shared<TabSearch>();
    auto first = plan->rows.size();
    plan->bookmarks = !append;
    auto here = std::make_pair(active_, editor.text_->view_state().cursor);
    size_t next = 0, previous = std::string::npos;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        auto &tab = *tabs_[i];
        auto positions = tab.bookmarks_.positions();
        if (positions.empty()) continue;
        auto g = plan->groups.size();
        plan->groups.push_back({tab.id_, tab.generation_, tab.revision_, tab.watch_serial_, tab.document_, {}, {}, {}});
        auto &group = plan->groups.back();
        const auto &text = tab.buffer_.text;
        auto name = tab.document_->path.empty() ? msg_id("Untitled ") + std::to_string(tab.id_) : display_path(tab.document_->path);
        if (!direction) {
            group.header = plan->rows.size();
            plan->rows.push_back({g, std::string::npos, true,
                {name, std::to_string(positions.size()) + msg_id(" bookmarks"), ":file"}});
        }
        size_t line = 1, last = 0;
        for (auto at : positions) {
            auto location = std::make_pair(i, at);
            if (location < here) previous = plan->rows.size();
            if (location <= here) next = plan->rows.size() + 1;
            std::string title;
            if (!direction) {
                line += std::count(text.begin() + last, text.begin() + at, '\n');
                last = at;
                auto mark = Bookmark::capture(text, at);
                mark.context.insert(mark.left, "│");
                title = std::to_string(line) + ": " + TabSearch::sample(mark.context);
            }
            plan->rows.push_back({g, group.hits.size(), true, {title, name, ":file"}});
            group.hits.push_back({uint32_t(at), uint32_t(at)});
        }
    }
    if (plan->rows.size() == first) return editor.status("No bookmarks. Ctrl+F2: mark the current position.");
    plan->mixed = append;
    results_ = std::move(plan);
    if (direction) {
        auto count = results_->rows.size();
        visit_result(direction > 0 ? next % count : previous == std::string::npos ? count - 1 : previous);
        show_results(false);
        return;
    }
    show_results(true);
    refresh_results();
    matches_->set_selected(first + 1);
    matches_->set_focus();
    editor.status("Bookmarks · F2: next · Shift+F2: previous · Ctrl+F2: toggle");
}

void EditorTabs::search_tabs(Editor &editor, bool preview) try {
    if (blocked()) return;
    if (searching_) return editor.status("Wait for the current search to finish.");
    auto plan = std::make_shared<TabSearch>();
    plan->origin = editor.id_;
    plan->query = editor.query_->text();
    plan->replacement = editor.replacement_->text();
    plan->regex = editor.regex_mode_;
    plan->match_case = editor.match_case_;
    plan->preview = preview;
    size_t budget = 64 * 1024 * 1024;
    for (const auto &tab : tabs_) {
        if (tab->document_->preview) continue;
        auto bytes = tab->buffer_.text.size() + tab->buffer_.endings.size();
        if (bytes > budget) return editor.status("Open buffers exceed the 64 MiB search limit.", true);
        budget -= bytes;
        plan->groups.push_back({tab->id_, tab->generation_, tab->revision_, tab->watch_serial_,
                                tab->document_, tab->buffer_, {}, {}});
    }
    submit_search(std::move(plan));
} catch (const std::bad_alloc &) {
    editor.status("Out of memory", true);
}

void EditorTabs::submit_search(std::shared_ptr<TabSearch> plan) try {
    show_results(false);
    searching_ = true;
    window_.editor->status(plan->applying ? "Checking selected changes…" : "Searching open tabs…");
    auto job = std::make_unique<FileJob>(Operation::SearchTabs, 0, 0);
    job->search = std::move(plan);
    io_.submit(std::move(job));
} catch (const std::bad_alloc &) {
    searching_ = false;
    window_.editor->status("Out of memory", true);
}

void EditorTabs::show_results(bool visible) {
    visit_->set_text(visible && results_->bookmarks ? "Go to mark" : "Go to hit");
    matches_->set_visible(visible);
    visit_->set_visible(visible);
    dismiss_->set_visible(visible);
    toggle_->set_visible(visible);
    include_marks_->set_visible(visible && !results_->preview && !results_->bookmarks && !results_->mixed);
    export_positions_->set_visible(visible);
    apply_->set_visible(visible && results_->preview);
    if (!visible) {
        results_.reset();
        matches_->set_entries({});
    }
    arrange(bounds());
    update();
}

void EditorTabs::refresh_results() {
    std::vector<ListEntry> entries;
    entries.reserve(results_->rows.size());
    size_t marked = 0;
    for (const auto &row : results_->rows) {
        auto &entry = entries.emplace_back(row.entry);
        const auto &doc = results_->groups[row.group];
        auto &header = entries[doc.header].title;
        if (row.hit == std::string::npos) header.insert(0, row.marked ? "[x] " : "[ ] ");
        else {
            entry.title.insert(0, row.marked ? "    [x] " : "    [ ] ");
            if (row.marked) ++marked;
            if (row.marked != results_->rows[doc.header].marked) header[1] = '-';
        }
    }
    matches_->set_entries(std::move(entries), true);
    apply_->set_enabled(marked != 0);
    export_positions_->set_enabled(marked != 0);
    export_positions_->set_text(msg_id("Export (") + std::to_string(marked) + ")…");
    apply_->set_text(msg_id("Apply (") + std::to_string(marked) + ")");
}

void EditorTabs::toggle_result() {
    int index = matches_->selected();
    if (!results_ || index < 0 || size_t(index) >= results_->rows.size()) return;
    auto &row = results_->rows[index];
    auto &doc = results_->groups[row.group];
    auto first = results_->rows.begin() + doc.header + 1, end = first + doc.hits.size();
    auto &header = results_->rows[doc.header];
    if (row.hit == std::string::npos) {
        header.marked = !header.marked;
        for (auto it = first; it != end; ++it) it->marked = header.marked;
    } else {
        row.marked = !row.marked;
        header.marked = std::any_of(first, end, [](const auto &item) { return item.marked; });
    }
    refresh_results();
    matches_->restore_selection(index);
    matches_->set_focus();
}

void EditorTabs::export_positions() {
    if (!results_ || !ready_for_file_list()) return;
    CollectionExport plan;
    for (const auto &row : results_->rows) {
        if (!row.marked || row.hit == std::string::npos) continue;
        const auto &group = results_->groups[row.group];
        auto *tab = source(group.id);
        if (!tab || tab->revision_ != group.revision || tab->document_ != group.base)
            return window_.editor->status("Stale selection. Repeat search or reopen bookmarks.", true);
        auto [it, added] = plan.positions.try_emplace(group.id, CollectionExport::Positions{group.revision, group.base, {}});
        if (added) plan.order.push_back(group.id);
        it->second.offsets.push_back(group.hits[row.hit].start);
    }
    if (plan.order.empty()) return;
    for (auto &[id, selection] : plan.positions) {
        auto &offsets = selection.offsets;
        std::sort(offsets.begin(), offsets.end());
        offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    }
    collection_->plan = std::move(plan);
    show_collection();
}

// Only an acknowledged save of the exact selected buffer may advance the
// binding. Reload, conflict resolution and intervening edits require review.
void EditorTabs::positions_saved(unsigned long owner, const FileJob &job, const std::shared_ptr<const Document> &document) {
    if (!collection_saves_) return;
    auto &positions = collection_->plan.positions;
    auto it = positions.find(owner);
    if (it == positions.end() || it->second.base != job.base || it->second.revision != job.revision) return;
    it->second.base = document;
    if (results_ && !results_->preview)
        for (auto &group : results_->groups)
            if (group.id == owner && group.base == job.base && group.revision == job.revision) group.base = document;
}

void EditorTabs::visit_result(int index) {
    if (blocked() || !results_ || index < 0 || size_t(index) >= results_->rows.size()) return;
    const auto &row = results_->rows[index];
    if (row.hit == std::string::npos && results_->preview) return toggle_result();
    const auto &doc = results_->groups[row.group];
    auto it = std::find_if(tabs_.begin(), tabs_.end(), [&](auto &tab) { return tab->id_ == doc.id; });
    if (it == tabs_.end() || (*it)->revision_ != doc.revision || (*it)->document_ != doc.base)
        return window_.editor->status(results_->bookmarks ? "Bookmarks changed. Ctrl+Shift+F2: refresh." : "Result out of date. Search again.", true);
    auto tab = *it;
    activate(it - tabs_.begin());
    if (blocked() || tab->revision_ != doc.revision || tab->document_ != doc.base) return;
    auto hit = doc.hits[row.hit == std::string::npos ? 0 : row.hit];
    // A one-hit index uses TextArea's normal reveal logic, including long
    // unwrapped lines, backwards jumps and zero-width regular expressions.
    if (tab->query_->is_visible() && !tab->across_) tab->show_search(false);
    tab->text_->set_match_index([hit](const auto &, size_t, size_t, auto &hits) { hits.push_back(hit); });
    tab->text_->navigate_match(false);
    tab->text_->set_search({}, tab->match_case_);
}

void EditorTabs::finish_search(std::shared_ptr<TabSearch> plan) try {
    searching_ = false;
    auto *editor = window_.editor;
    if (!editor) return;
    if (!plan->error.empty()) return editor->status(plan->error, true);
    if (blocked()) return editor->status("Search cancelled. Finish the current action first.", true);
    auto *origin = source(plan->origin);
    if (!origin || !origin->across_ || origin->query_->text() != plan->query ||
        origin->match_case_ != plan->match_case || origin->regex_mode_ != plan->regex ||
        (plan->preview && origin->replacement_->text() != plan->replacement))
        return editor->status("Search options changed. Search again.", true);
    if (!plan->applying) {
        results_ = std::move(plan);
        show_results(true);
        refresh_results();
        matches_->set_selected(1);
        matches_->set_focus();
        return editor->status(std::to_string(results_->count) + msg_id(" matches in open tabs."));
    }

    replace_group(plan.get(), true);
} catch (const std::bad_alloc &) {
    show_results(false);
    window_.editor->status("Out of memory", true);
}

void EditorTabs::project_patch(Editor &editor, std::unique_ptr<FileJob> job) try {
    auto &plan = *job->project_patch;
    if (plan.root.empty()) {
        auto picker = std::make_shared<FilePicker>(ui_text("Choose patch base folder"), false,
            job->path.substr(0, job->path.rfind('/') + 1), &window_);
        editor.picker_ = picker;
        picker->choose_directory().connect([this, &editor, pending = std::shared_ptr<FileJob>(std::move(job))]
                                           (const std::string &path, file_version_t version) {
            if (!pending->project_patch || !editor.current_pair(*pending) || editor.closing_ || editor.saving_ || path.empty())
                return editor.status("Document changed. Choose again.", true);
            auto &plan = *pending->project_patch;
            plan.root = path;
            if (plan.root.size() > 1 && plan.root.back() == '/') plan.root.pop_back();
            plan.directory = version;
            project_patch(editor, std::make_unique<FileJob>(std::move(*pending)));
        });
        return picker->show();
    }

    const bool capture = job->fragments.empty();
    size_t remaining = 32 * 1024 * 1024;
    for (auto &file : plan.files) {
        const auto path = (plan.root == "/" ? "" : plan.root) + "/" + file.relative;
        Editor *target = nullptr;
        for (auto &tab : tabs_) {
            if (tab->document_->path != path) continue;
            if (target) return editor.status(msg_id("Ambiguous alias") + ": " + display_path(path), true);
            target = tab.get();
        }
        if (!target || target->closing_ || target->document_->preview || !target->document_->version.filesystem)
            return editor.status(msg_id("Open the patch target first: ") + display_path(path), true);
        for (auto &tab : tabs_)
            if (tab.get() != target && tab->document_->same_identity(*target->document_))
                return editor.status(msg_id("Ambiguous alias") + ": " + display_path(path), true);
        if (capture) {
            size_t bytes = target->buffer_.text.size() + target->buffer_.endings.size();
            if (bytes > remaining) return editor.status("Patch exceeds comparison or size limits.", true);
            remaining -= bytes;
            file.id = target->id_;
            file.base = target->document_;
            file.generation = target->generation_;
            file.revision = target->revision_;
            file.watch = target->watch_serial_;
            file.before = target->buffer_;
        } else if (target->id_ != file.id || target->document_ != file.base || target->revision_ != file.revision ||
                   target->generation_ != file.generation || target->watch_serial_ != file.watch) {
            return editor.status("Tab or disk changed. Preview again.", true);
        }
    }
    if (capture) {
        editor.interactive_ = {job->generation, job->op};
        editor.status("Checking unified diff…");
        return editor.io_.submit(std::move(job));
    }
    if (job->op == Operation::CompareDocument) return editor.review_->present(std::move(job));

    // Reuse the atomic multi-tab history boundary, including its recovery
    // queue, memory accounting, disk preflight and guarded group replay.
    TabSearch changes;
    for (auto &file : plan.files) {
        if (!file.selected) continue;
        changes.count += file.selected;
        changes.groups.push_back({file.id, file.generation, file.revision, file.watch, file.base,
                                  std::move(file.before), {}, {}});
        auto &doc = changes.groups.back();
        doc.hits.push_back({0, uint32_t(doc.buffer.text.size())});
        doc.edit.text = std::move(file.after.text);
        doc.edit.lengths.push_back(uint32_t(doc.edit.text.size()));
        doc.edit.metadata = {doc.buffer.endings, std::move(file.after.endings)};
    }
    if (!changes.count) return editor.status("Cannot apply the selected changes.", true);
    replace_group(&changes, true, job.get());
} catch (const std::bad_alloc &) {
    editor.status("Out of memory", true);
}

void EditorTabs::replace_group(TabSearch *plan, bool redo, const FileJob *patch) try {
    auto *editor = window_.editor;
    if (blocked()) return;
    if (searching_ || batch_ != Batch::Idle || restoring_ || (watch_fd_ >= 0 && !drain_events()))
        return editor->status("Workspace busy. Preview again.", true);

    struct Member {
        Editor *tab;
        TabSearch::Group *doc;
        std::shared_ptr<TextArea> previous;
        BufferHistory::Step step;
        std::shared_ptr<RecoveryStore> retired;
        bool dirty{};
    };
    // A manual save may legitimately rebind the baseline. The identity of
    // the adjacent history edge, not equality of text, authorizes replay.
    std::vector<TabSearch::Group> replay;
    if (!plan) {
        if (replacement_tabs_.empty()) return editor->status("No replacement group.", true);
        for (auto id : replacement_tabs_) {
            auto *tab = source(id);
            if (!tab) return editor->status("Group unavailable. A tab was closed.", true);
            if (!tab->history_.at(redo, replacement_serial_))
                return editor->status("Group unavailable. Check local edits and undo history.", true);
            replay.push_back({id, tab->generation_, tab->revision_, tab->watch_serial_, tab->document_, {}, {}, {}});
        }
    }
    auto current = [](Editor *tab, const TabSearch::Group &doc) {
        return tab && !tab->closing_ && !tab->saving_ && !tab->modal() && !tab->deferred_ &&
            (!tab->interactive_ || tab->interactive_->first != tab->generation_) &&
            tab->generation_ == doc.generation && tab->revision_ == doc.revision && tab->document_ == doc.base &&
            tab->watch_serial_ == doc.watch && !tab->move_cookie_ && !doc.base->unresolved && !doc.base->sync_pending &&
            !doc.base->preview && !tab->conflict_ && tab->observed_.change == DiskChange::Unchanged;
    };
    std::list<Member> members;
    std::vector<unsigned long> ids;
    DocumentIO::Jobs jobs;
    size_t remaining = BufferHistory::Budget::limit, inverse = remaining;
    for (auto &doc : plan ? plan->groups : replay) {
        if (plan && doc.hits.empty()) continue;
        auto *tab = source(doc.id);
        if (!current(tab, doc) || (plan && (tab->text_->text() != doc.buffer.text ||
            tab->buffer_.endings != doc.buffer.endings || tab->buffer_.encoding != doc.buffer.encoding ||
            tab->buffer_.preferred != doc.buffer.preferred || tab->buffer_.converted != doc.buffer.converted)))
            return editor->status("Tab or disk changed. Preview again.", true);
        auto &member = members.emplace_back();
        member.tab = tab;
        member.doc = &doc;
        member.previous = tab->text_;
        if (doc.unchanged) continue;
        ids.push_back(doc.id);
        std::string error;
        if (plan && !tab->stage_replacement(doc, member.step, error))
            return editor->status(error.empty() ? "Invalid replacement. Preview again." : error, true);
        const auto &next = tab->history_.prepare(member.step, redo, tab->buffer_, tab->bookmarks_, *tab->text_);
        if (member.step.charge > remaining || member.step.inverse_charge > inverse)
            return editor->status("Group exceeds undo budget. Select fewer tabs.", true);
        remaining -= member.step.charge;
        inverse -= member.step.inverse_charge;
        member.dirty = tab->kept_local_ || doc.base->dirty(next);
        if (member.dirty || tab->recovery_published_) {
            auto job = tab->request(member.dirty ? Operation::Publish : Operation::Remove);
            job->revision = doc.revision + 1;
            job->store = tab->recovery_;
            if (member.dirty) job->buffer = next;
            else member.retired = std::make_shared<RecoveryStore>();
            jobs.push_back(std::move(job));
        }
    }
    auto message = plan ? msg_id(patch ? "Applied hunks: " : "Replaced: ") + std::to_string(plan->count) + msg_id(". Ctrl+Alt+Z/Y: group undo/redo. Save manually.") :
        redo ? msg_id("Group reapplied. Save manually.") : msg_id("Group undone. Save manually.");
    for (auto &member : members) {
        auto disk = member.doc->base->inspect();
        if (disk.change != DiskChange::Unchanged) {
            member.tab->inspected(disk);
            return editor->status("Disk conflict. Review before replacing.", true);
        }
    }
    if (watch_fd_ >= 0 && !drain_events()) return editor->status("Workspace busy. Preview again.", true);
    for (auto &member : members)
        if (!current(member.tab, *member.doc)) return editor->status("Tab or disk changed. Preview again.", true);
    if (patch && (!patch->project_patch->attached_to_root() || patch->document.inspect().change != DiskChange::Unchanged))
        return editor->status("Patch, folder or document changed. Review again.", true);

    // No callbacks or allocations between the first and last model swaps.
    replacement_tabs_.swap(ids);
    replacement_serial_ = ++buffer_budget_.serial;
    for (auto &member : members) {
        if (member.doc->unchanged) continue;
        auto *tab = member.tab;
        tab->history_.commit(member.step, tab->buffer_, tab->bookmarks_, tab->text_, replacement_serial_);
        ++tab->revision_;
        tab->autosave_paused_ = true;
        tab->recovery_published_ = member.dirty;
        if (member.retired) tab->recovery_.swap(member.retired);
    }
    editor->history_.trim();
    if (!jobs.empty()) io_.submit(jobs);
    for (auto &member : members) {
        if (member.doc->unchanged) continue;
        auto *tab = member.tab;
        tab->cancel_autosave();
        tab->cancel_recovery();
        tab->attach_area(member.previous);
    }
    for (auto &member : members) {
        if (member.doc->unchanged) continue;
        auto *tab = member.tab;
        if (tab->query_->is_visible()) tab->show_search(false);
        tab->restore_area(member.previous, member.step.incoming);
        tab->changed(true);
    }
    checkpoint();
    editor->focus_editor();
    editor->status(std::move(message));
} catch (const std::bad_alloc &) {
    window_.editor->status("Out of memory", true);
}

EditorTabs::EditorTabs(EditorWindow &window, BufferHistory::Budget &buffer_budget)
    : Widget("EditorTabs"), window_(window), buffer_budget_(buffer_budget) {
    if (!ready()) return;
    auto bind = [this](const auto &button, WorkspaceAction action) {
        button->on_click.connect([this, action]() { workspace_action(action); });
    };
    bind(spaces_->create, WorkspaceAction::Create);
    bind(spaces_->rename, WorkspaceAction::Rename);
    bind(spaces_->overwrite, WorkspaceAction::Update);
    bind(spaces_->erase, WorkspaceAction::Erase);
    bind(spaces_->preview, WorkspaceAction::Preview);
    bind(spaces_->refresh, WorkspaceAction::List);
    bind(spaces_->append, WorkspaceAction::Append);
    bind(spaces_->replace, WorkspaceAction::Replace);
    spaces_->confirm->on_click.connect([this]() {
        if (spaces_->pending) workspace_action(*spaces_->pending, true);
    });
    spaces_->back->on_click.connect([this]() {
        if (spaces_->busy) return;
        if (spaces_->pending) spaces_->cancel->on_click();
        else if (spaces_->reviewing) workspace_action(WorkspaceAction::List);
        else hide_workspaces();
    });
    spaces_->locate->on_click.connect([this]() {
        auto &panel = *spaces_;
        int i = panel.list->selected();
        if (panel.busy || i < 0 || size_t(i) >= panel.model.rows.size() || (panel.picker && panel.picker->is_visible())) return;
        auto path = panel.model.rows[i].view.path;
        if (path.empty()) return;
        panel.picker = std::make_shared<FilePicker>("Locate moved document", false, path, &window_);
        panel.picker->set_multiple(true);
        panel.picker->on_paths.connect([this, i](const auto &files) {
            if (!managing_workspaces() || spaces_->busy || !spaces_->reviewing || files.size() != 1) return;
            spaces_->model.picked = files.front();
            spaces_->model.slot = i;
            workspace_action(WorkspaceAction::Locate);
        });
        panel.picker->show();
    });
    repair_->back->on_click.connect([this]() { finish_repair(false); });
    repair_->apply->on_click.connect([this]() { finish_repair(true); });
    repair_->use_folder->on_click.connect([this]() {
        if (!repair_->closed || repair_->saving || (repair_->picker && repair_->picker->is_visible())) return;
        int i = repair_->list->selected();
        if (i < 0 || size_t(i) >= repair_->items.size()) return;
        const auto &row = repair_->items[i];
        repair_->picker = std::make_shared<FilePicker>("Locate closed document", false, row.original.path, &window_);
        repair_->picker->set_multiple(true);
        repair_->picker->on_paths.connect([this, id = row.slot, serial = repair_->serial](const auto &files) {
            if (!repairing() || repair_->saving || serial != repair_->serial) return;
            if (files.size() != 1) {
                repair_->message = "Select exactly one document.";
                return repair_->update();
            }
            repair_->to->set_text("");
            repair_->invalidate_preview();
            repair_->message = "Single file preview — toggle approval to accept a changed or replaced file.";
            auto job = std::make_unique<FileJob>(Operation::FollowRename, repair_->serial, 0);
            job->closed_mode = true;
            job->closed_id = id;
            job->picked = files.front();
            job->relocations = repair_->items;
            io_.submit(std::move(job));
        });
        repair_->picker->show();
    });
    repair_->browse->on_click.connect([this]() {
        if (repair_->picker && repair_->picker->is_visible()) return;
        repair_->picker = std::make_shared<FilePicker>("Choose moved project folder", false, "", &window_);
        repair_->picker->choose_directory().connect([this](const std::string &path, file_version_t version) {
            if (!repairing() || repair_->saving) return;
            repair_->to->set_text(path);
            repair_->picked = version;
            repair_->invalidate_preview();
        });
        repair_->picker->show();
    });
    repair_->check->on_click.connect([this]() {
        repair_->invalidate_preview();
        repair_->check->set_enabled(false);
        repair_->check->set_text("Checking…");
        auto job = std::make_unique<FileJob>(repair_->live ? Operation::FollowRename : Operation::PreviewRelocation,
                                             repair_->serial, 0);
        job->path = repair_->from->text();
        job->new_folder = repair_->to->text();
        job->destination_parent = repair_->picked;
        job->relocations = repair_->items;
        io_.submit(std::move(job));
    });
    for (auto button : {previous_, next_, close_, save_all_, export_tabs_, clipboard_button_, disk_button_, rescue_, skip_, stop_}) add_child(button);
    rescue_->set_visible(false);
    rescue_->on_click.connect([this]() {
        if (batch_ != Batch::Paused || !plan_ || blocked()) return;
        show_batch(plan_, true);
        batch_review_->pick_folder();
    });
    window_.review_disk = [this]() { show_disk(); };
    disk_button_->on_click.connect(window_.review_disk);
    disk_->cancel->on_click.connect([this]() { finish_disk(false); });
    disk_->apply->on_click.connect([this]() { finish_disk(true); });
    disk_->measure_copy.connect([this](size_t i) {
        const auto &row = disk_->rows[i];
        auto *tab = source(row.owner);
        if (!tab || !row.matches(disk_row(*tab))) return refresh_disk();
        auto job = tab->request(Operation::MeasureSave);
        job->external = row.disk;
        job->buffer = tab->buffer_;
        disk_->measuring.emplace(i, row);
        io_.submit(std::move(job));
    });
    clipboard_button_->on_click.connect([this]() { open_clipboard(); });
    clipboard_->cancel->on_click.connect([this]() { close_clipboard(false); });
    clipboard_->open->on_click.connect([this]() { close_clipboard(true); });
    export_tabs_->on_click.connect([this]() { show_collection(); });
    collection_->back->on_click.connect([this]() { cancel_collection(); });
    collection_->base->on_click.connect([this]() { pick_collection(false); });
    collection_->absolute->on_click.connect([this]() {
        collection_->plan.folder.clear();
        check_collection();
    });
    collection_->check->on_click.connect([this]() { check_collection(); });
    collection_->format->on_click.connect([this]() {
        auto &plan = collection_->plan;
        if (plan.progress || plan.positions.empty()) return;
        plan.versioned = !plan.versioned;
        check_collection();
    });
    collection_->reveal->on_click.connect([this]() {
        if (!collecting() || collection_->source || collection_->plan.progress || collection_->confirm->is_visible() ||
            (collection_->picker && collection_->picker->is_visible())) return;
        reveal_tabs(collection_->plan.order, true);
    });
    collection_->save->on_click.connect([this]() { save_collection(); });
    collection_->load->on_click.connect([this]() { pick_import(); });
    collection_->scan->on_click.connect([this]() { scan_import(false, true); });
    collection_->retry->on_click.connect([this]() {
        if (!collection_->can_retry || collection_->plan.progress) return;
        collection_->source = retry_import_.source;
        collection_->plan.folder = retry_import_.base;
        collection_->plan.parent = retry_import_.parent;
        import_stream_ = retry_import_.stream;
        retrying_import_ = true;
        scan_import(false);
    });
    collection_->write->on_click.connect([this]() {
        if (collection_->source) scan_import(true);
        else pick_collection(true);
    });
    add_child(matches_);
    for (auto button : {visit_, toggle_, include_marks_, apply_, export_positions_, dismiss_}) add_child(button);
    show_results(false);
    matches_->on_activated.connect([this](int i) { visit_result(i); });
    visit_->on_click.connect([this]() { visit_result(matches_->selected()); });
    toggle_->on_click.connect([this]() { toggle_result(); });
    include_marks_->on_click.connect([this]() { bookmarks(0, true); });
    export_positions_->on_click.connect([this]() { export_positions(); });
    dismiss_->on_click.connect([this]() {
        show_results(false);
        if (window_.editor) window_.editor->focus_editor();
    });
    apply_->on_click.connect([this]() {
        if (blocked() || !results_ || !results_->preview) return;
        results_->applying = true;
        submit_search(std::move(results_));
    });
    skip_->set_visible(false);
    stop_->set_visible(false);
    save_all_->on_click.connect([this]() { save_all(); });
    formats_->charset->on_click.connect([this]() {
        auto &kind = formats_->encoding;
        if (!kind) kind = Encoding::Utf8;
        else if (*kind == Encoding::Utf16RawBE) kind.reset();
        else kind = Encoding(int(*kind) + 1);
        scan_formats();
    });
    formats_->lines->on_click.connect([this]() {
        auto &e = formats_->ending;
        e = !e ? Buffer::lf : e == Buffer::lf ? Buffer::crlf : e == Buffer::crlf ? Buffer::cr : 0;
        scan_formats();
    });
    formats_->check->on_click.connect([this]() { scan_formats(); });
    formats_->cancel->on_click.connect([this]() { finish_formats(false); });
    formats_->apply->on_click.connect([this]() { finish_formats(true); });
    formats_->save->on_click.connect([this]() { finish_formats(true, true); });
    selection_->apply->on_click.connect([this]() { if (selection_->is_visible()) select_saves(false); });
    selection_->stop->on_click.connect([this]() { if (selection_->is_visible()) select_saves(true); });
    batch_review_->window = &window_;
    batch_review_->check.connect([this](Operation op, bool generate, std::optional<FilePicker::SaveTarget> target, size_t index) {
        auto &panel = *batch_review_;
        if (panel.busy || !panel.rescuing) return;
        const bool publish = op == Operation::PublishRescue;
        panel.busy = true;
        panel.attempted |= publish;
        panel.message = publish ? "Publishing independent copies…" : "Checking names and free space…";
        panel.set_enabled(false);
        panel.update();
        auto job = std::make_unique<FileJob>(op, 0, 0);
        job->selection = std::move(target);
        job->batch_index = index;
        job->batch = panel.plan;
        job->automatic = generate;
        io_.submit(std::move(job));
    });
    batch_review_->cancel->on_click.connect([this]() { cancel_batch(false); });
    batch_review_->compare->on_click.connect([this]() {
        if (batch_review_->picking() || batch_review_->rescuing) return;
        if (batch_review_->live) return cancel_batch(true);
        auto index = batch_review_->selected();
        auto &entries = batch_review_->plan->entries;
        if (size_t(index) < entries.size() && entries[index].draft) {
            entries[index].choice = SaveBatch::Choice::Skip;
            batch_review_->refresh();
        }
    });
    batch_review_->apply->on_click.connect([this]() { apply_batch(); });
    skip_->on_click.connect([this]() { resume_saves(true); });
    stop_->on_click.connect([this]() { stop_saves(); });
    previous_->on_click.connect([this]() { cycle(true); });
    next_->on_click.connect([this]() { cycle(false); });
    close_->on_click.connect([this]() {
        if (!blocked()) window_.editor->transition(Editor::Transition::Close);
    });
    // The first editable tab must already have the account's clean baseline.
    io_.submit(std::make_unique<FileJob>(Operation::LoadPreferences, 0, 0));
    io_.submit(std::make_unique<FileJob>(Operation::CheckMove, 0, 0));
    auto interrupted = std::make_unique<FileJob>(Operation::LoadBatch, 0, 0);
    interrupted->batch = std::make_shared<SaveBatch>();
    io_.submit(std::move(interrupted));
    for (const char *name : {"recent", "versions"}) {
        auto job = std::make_unique<FileJob>(Operation::RecoverProfile, 0, 0);
        job->path = name;
        submit_profile(std::move(job));
    }
    window_.set_close_guard([this]() {
        if (tabs_.empty()) return true;
        if (window_.editor->review_->publishing()) return false;
        if (window_.editor->conflict_ && window_.editor->review_->is_visible()) window_.editor->end_review();
        if (!committing_ && !window_.editor->modal() && !window_.editor->closing_) {
            stop_saves(true);
            window_active_ = window_.editor->id_;
            ++negotiation_;
            close_all();
        }
        return false;
    });
    Application::instance()->watch_fd(io_.fd(), [this]() {
        for (auto &job : io_.take()) {
            if (window_.closed) return;
            if (job->op == Operation::MeasureSave && job->external) {
                auto pending = std::exchange(disk_->measuring, {});
                if (!pending || !reviewing_disk()) continue;
                auto &[i, expected] = *pending;
                auto *tab = source(job->owner);
                if (!tab || i >= disk_->rows.size() || !expected.matches(disk_->rows[i]) ||
                    !expected.matches(disk_row(*tab))) refresh_disk();
                else if (!job->error.empty()) window_.editor->status(job->error, true);
                else disk_->pick_copy(i, job->output_bytes);
                continue;
            }
            if (job->op == Operation::MeasureRescue || job->op == Operation::CheckRescue || job->op == Operation::PublishRescue) {
                auto &panel = *batch_review_;
                if (job->batch != panel.plan) continue;
                panel.busy = false;
                panel.set_enabled(true);
                if (job->op == Operation::MeasureRescue && job->error.empty()) {
                    panel.pick_first_copy(*job);
                    continue;
                }
                size_t remaining = 0, copies = 0;
                for (auto &e : panel.plan->entries) {
                    if (e.record.saved && e.record.copy) ++copies;
                    else if (e.included && !e.record.saved && !e.record.skipped) ++remaining;
                }
                panel.message = !job->error.empty() ? job->error : panel.plan->ready_to_copy ?
                    (panel.plan->rescue_only ? "Review names · Rescue journal in destination · Ctrl+Alt+R to reopen" :
                     "Review targets · Edit selected name below · Originals stay open") :
                    std::to_string(copies) + msg_id(" copies saved · ") + std::to_string(remaining) + msg_id(" pending") +
                    (remaining ? msg_id(" · Check plan to retry") : msg_id(" · Originals unchanged"));
                panel.refresh();
                continue;
            }
            if (job->op == Operation::RetryManifest) {
                if (job->batch != plan_) continue;
                progress_error_ = job->batch_error;
                batch_ = progress_error_.empty() || stopping_ ? Batch::Ready : Batch::Manifest;
                if (batch_ == Batch::Manifest) window_.editor->show_manifest(job->issue);
                if (!progress_error_.empty()) window_.editor->status(message_part(progress_error_) + msg_id(" · Retry queue"), true);
                save_controls();
                continue;
            }
            if (job->op == Operation::PrepareBatch || job->op == Operation::SelectBatch) {
                if (job->batch != plan_) continue;
                if (!job->error.empty() && plan_->issue.recoverable() && !stopping_) {
                    for (auto &entry : plan_->entries) entry.problem = job->error;
                    plan_->needs_review = true;
                    batch_ = Batch::Ready;
                    continue;
                }
                if (!job->error.empty()) {
                    plan_.reset();
                    stopping_ = true;
                    progress_error_ = job->error;
                    finish_saves();
                } else {
                    if (!plan_->needs_review) {
                        for (auto it = saves_.begin(); it != saves_.end();) {
                            auto choice = plan_->entries[it->index].choice;
                            if (choice == SaveBatch::Choice::Skip) {
                                ++save_results_.skipped;
                                it = saves_.erase(it);
                            } else {
                                it->copy = choice == SaveBatch::Choice::Copy;
                                ++it;
                            }
                        }
                    }
                    batch_ = Batch::Ready;
                }
                continue;
            }
            if (job->op == Operation::SkipBatch || job->op == Operation::EndBatch) {
                if (job->batch == plan_ && !job->batch_error.empty()) {
                    progress_error_ = job->batch_error;
                    stopping_ = true;
                } else if (!job->batch_error.empty() && window_.editor) window_.editor->status(job->batch_error, true);
                if (job->op == Operation::EndBatch && job->batch == plan_ && batch_ == Batch::Ending) {
                    if (plan_->committed || plan_->failed) {
                        if (progress_error_.empty()) progress_error_ = "Previous batch still needs recovery";
                        stopping_ = true;
                    }
                    plan_.reset();
                    batch_ = Batch::Ready;
                }
                continue;
            }
            if (job->profile_job && (job->op == Operation::Collection || job->op == Operation::SearchTabs)) {
                finish_profile(std::move(job));
                continue;
            }
            if (job->op == Operation::Collection) {
                finish_collection(*job);
                continue;
            }
            if (job->op == Operation::Reveal) {
                launch_reveal(*job);
                continue;
            }
            if (job->op == Operation::CommitRelocation) {
                repair_->publishing(false);
                restoring_ = false;
                if (!job->error.empty() && job->recovery_state == RecoveryState::Ready) {
                    repair_->invalidate_preview();
                    repair_->message = job->error;
                    repair_->check->set_focus();
                    continue;
                }
                if (!job->error.empty()) {
                    // The rename succeeded but durability still needs confirmation.
                    auto retry = std::make_unique<FileJob>(Operation::ResolveSession, 0, 0);
                    retry->session = session_;
                    submit_profile(std::move(retry));
                }
                for (auto &move : job->relocations) {
                    for (auto &[index, view] : skipped_views_) {
                        if (index == move.slot && view.path == move.original.path)
                            view = move.original.relocated(move.path, *move.preview, move.moved);
                    }
                    approved_moves_.push_back(std::move(move));
                }
                finish_repair(false);
                continue;
            }
            if (job->op == Operation::FollowRename && !job->relocations.empty() && (job->automatic || job->confirm)) {
                finish_folder(*job);
                continue;
            }
            if (job->op == Operation::PreviewRelocation || (job->op == Operation::FollowRename && !job->relocations.empty())) {
                if (repairing() && repair_->serial == job->generation) {
                    repair_->items = std::move(job->relocations);
                    repair_->check->set_text("Preview");
                    repair_->check->set_enabled(true);
                    repair_->refresh();
                    repair_->list->set_focus();
                }
                continue;
            }
            if (job->op == Operation::SearchTabs) {
                if (auto task = std::dynamic_pointer_cast<WorkspaceTask>(job->search)) finish_workspace(*task);
                else if (auto scan = std::dynamic_pointer_cast<CollectionScan>(job->search)) finish_import(*scan);
                else if (auto scan = std::dynamic_pointer_cast<ClipboardScan>(job->search)) finish_clipboard(*scan);
                else if (auto scan = std::dynamic_pointer_cast<FormatScan>(job->search)) scanned_formats(*scan);
                else finish_search(std::static_pointer_cast<TabSearch>(job->search));
                continue;
            }
            if (job->op == Operation::LoadPreferences && !job->profile_job) {
                preferences_ = job->preferences;
                add();
                window_.focus_ready();
                if (pending_collection_) {
                    review_collection(std::move(*pending_collection_));
                    pending_collection_.reset();
                }
                if (!job->error.empty()) {
                    job->profile_job = true;
                    finish_profile(std::move(job));
                }
                continue;
            }
            if (job->profile_job) {
                finish_profile(std::move(job));
                continue;
            }
            if (!job->owner) {
                arrivals_.push_back(std::move(job));
                continue;
            }
            auto found = std::find_if(tabs_.begin(), tabs_.end(), [&](auto &tab) { return tab->id_ == job->owner; });
            if (found == tabs_.end()) continue;
            auto tab = *found; // The completion may remove its own tab.
            bool closing = tab->closing_;
            tab->complete(std::move(job));
            if (closing && !tab->closing_ && !tab->allow_close_) committing_ = false;
        }
        dispatch();
    });
}

void EditorTabs::save_preferences(EditorPreferences value, bool reset) {
    if (saving_preferences_ || blocked()) return;
    auto job = std::make_unique<FileJob>(reset ? Operation::ResetPreferences : Operation::SavePreferences, 0, 0);
    job->previous_preferences = preferences_;
    job->preferences = value;
    saving_preferences_ = true;
    preferences_ = value;
    for (auto &tab : tabs_) tab->refresh_defaults(true);
    submit_profile(std::move(job));
}

EditorTabs::ProfileQueue &EditorTabs::profile_queue(const FileJob &job) {
    auto op = job.op;
    if (job.session) return session_queue_;
    if (op == Operation::RecoverProfile) return job.path == "versions" ? archive_queue_ : history_queue_;
    if (op == Operation::LoadPreferences || op == Operation::SavePreferences || op == Operation::ResetPreferences) return defaults_queue_;
    return op == Operation::ClearVersions ? archive_queue_ : history_queue_;
}

void EditorTabs::advance_profile(ProfileQueue &queue) {
    if (queue.active || queue.jobs.empty() || !queue.jobs.front()->error.empty()) return;
    queue.active = true;
    io_.submit(std::move(queue.jobs.front()));
    queue.jobs.pop_front();
}

void EditorTabs::submit_profile(std::unique_ptr<FileJob> job) {
    job->profile_job = true;
    auto &queue = profile_queue(*job);
    // While a write is blocked only the latest adjacent cursor update matters.
    if ((job->op == Operation::UpdatePosition || job->op == Operation::SaveSession) && !queue.jobs.empty()) {
        auto &last = *queue.jobs.back();
        if (last.op == job->op && last.base == job->base && last.error.empty()) queue.jobs.pop_back();
    }
    queue.jobs.push_back(std::move(job));
    advance_profile(queue);
}

void EditorTabs::export_history(Editor &owner, std::optional<FilePicker::SaveTarget> target, uint64_t bytes) {
    auto &panel = *owner.recents_->export_panel;
    auto &state = panel.state;
    auto &plan = state.plan;
    if (!panel.is_visible() || plan.progress) return;
    if (!target) {
        plan.tabs.clear();
        plan.positions.clear();
        for (auto &row : state.rows) {
            for (const auto &tab : tabs_) {
                // The worker checks the parent and content fingerprint before decoding.
                if (row.item.path == tab->document_->path &&
                    SzpontDesktop::DocumentLaunch::same_object(row.item.version, tab->document_->version) &&
                    row.item.version.changes == tab->document_->version.changes) {
                    row.encoding = tab->document_->baseline.encoding;
                    break;
                }
            }
        }
        state.error.clear();
    }
    // A blocked profile write must not leave the modal review waiting for F10.
    if (history_blocked()) return panel.refresh("History change blocked. F10: review pending change.");
    if (history_queue_.active || !history_queue_.jobs.empty()) return panel.refresh("History busy. Refresh again.");
    auto job = owner.request(target ? Operation::Collection : Operation::SearchTabs);
    if (target) {
        if (plan.tabs.size() != state.rows.size() || !state.error.empty()) return panel.refresh("Refresh the preview before exporting.");
        for (auto id : plan.order) {
            auto &row = state.rows.at(id - 1);
            if (!row.problem.empty() || (row.changed && !row.approved)) return panel.refresh("Refresh the preview before exporting.");
        }
        job->selection = std::move(target);
        job->approved_bytes = bytes;
        job->collection = std::make_unique<CollectionExport>(plan);
        // Include live buffers in the publisher's destination alias checks,
        // without making them sources or changing their recovery leases.
        for (auto &tab : tabs_) {
            if (tab->saving_) return panel.refresh("Tabs changed. Refresh the preview before exporting.");
            job->collection->tabs.push_back({0, 0, 0, tab->document_, true});
        }
        job->collection->progress = plan.progress = std::make_shared<ExportProgress>();
    } else {
        plan.progress = std::make_shared<ExportProgress>();
        job->search = std::make_shared<RecentExport>(state);
    }
    panel.refresh(job->selection ? "Verifying and exporting… · Esc to cancel" : "Checking documents…");
    submit_profile(std::move(job));
}

void EditorTabs::finish_profile(std::unique_ptr<FileJob> job) {
    auto &queue = profile_queue(*job);
    queue.active = false;
    auto *editor = window_.editor;
    if (job->op == Operation::SearchTabs || job->op == Operation::Collection) {
        if (auto *owner = source(job->owner)) {
            auto &panel = *owner->recents_->export_panel;
            auto scan = std::dynamic_pointer_cast<RecentExport>(job->search);
            auto progress = scan ? scan->plan.progress : job->collection->progress;
            if (panel.is_visible() && progress == panel.state.plan.progress) {
                bool cancelled = progress->state == ExportProgress::Cancelled;
                if (scan && !cancelled) panel.state = std::move(*scan);
                panel.state.plan.progress.reset();
                if (scan && cancelled) panel.back->on_click();
                else if (!scan && job->result == StoreResult::Saved) {
                    panel.back->on_click();
                    owner->hide_recent();
                    owner->status(msg_id("Exported ") + display_path(job->selection->path));
                } else {
                    if (!scan) for (size_t i = 0; i < panel.state.rows.size(); ++i) {
                        auto &problem = job->collection->tabs[i].problem;
                        if (!problem.empty()) panel.state.rows[i].problem = problem;
                    }
                    panel.refresh(cancelled ? "Export cancelled." : job->error);
                    panel.focus();
                }
            }
        }
    } else if (job->op == Operation::RepairClosed) {
        repair_->publishing(false);
        if (!job->error.empty() && !job->profile.published.filesystem) {
            repair_->invalidate_preview();
            repair_->message = job->error;
            repair_->update();
        } else {
            for (auto &move : job->relocations) {
                auto row = std::find_if(job->closed.begin(), job->closed.end(), [&](const auto &tab) { return tab.id == move.slot; });
                if (row == job->closed.end()) continue;
                auto open = std::make_unique<FileJob>(Operation::Open, 0, 0);
                open->path = move.path;
                open->reopen = std::move(*row);
                open->requested_at = job->requested_at;
                open->relocations.push_back(std::move(move));
                queued_opens_.push_back({std::move(open), {}});
            }
            if (!job->error.empty()) {
                // The rename committed. Retry only durability, never the open.
                job->op = Operation::RefreshRecent;
                editor->status(message_part(job->error) + msg_id(" F10: review pending change."), true);
                queue.jobs.push_front(std::move(job));
            }
            finish_repair(false);
        }
    } else if (job->op == Operation::ListRecent && job->closed_mode) {
        auto it = std::find_if(job->closed.begin(), job->closed.end(), [&](const auto &tab) {
            return !job->closed_id || tab.id == job->closed_id;
        });
        if (editor && !committing_) {
            if (!job->error.empty()) editor->status(job->error, true);
            else if (!job->history_enabled) editor->status("History is off.");
            else if (it == job->closed.end()) editor->status(job->closed_id ? "Closed tab no longer available." : "No recently closed documents.");
            else {
                auto open = std::make_unique<FileJob>(Operation::Open, 0, 0);
                open->path = it->view.path;
                open->reopen = std::move(*it);
                open->requested_at = job->requested_at;
                queued_opens_.push_back({std::move(open), {}});
            }
        }
    } else if (!job->error.empty()) {
        if (job->op == Operation::LoadSession) {
            tracking_ = restoring_ = false;
            if (startup_) scan(); // Recovery leases are independent of the workspace manifest.
            startup_ = false;
        }
        if (editor) editor->status(message_part(job->error) + msg_id(" F10: review pending change."), true);
        queue.jobs.push_front(std::move(job));
    } else if (&queue == &session_queue_) {
        if (job->discard_profile) {
            tracking_ = restoring_ = clearing_ = false;
            queue.jobs.clear();
            if (editor) editor->status("Session tracking stopped. Recovery files kept.");
        } else if (job->op == Operation::ResolveSession) {
            if (editor) editor->status("Session publication confirmed.");
        } else if (job->op == Operation::LoadSession) {
            if (!job->recovery_error.empty()) {
                auto retry = std::make_unique<FileJob>(Operation::ResolveSession, 0, 0);
                retry->session = session_;
                retry->profile_job = true;
                retry->error = job->recovery_error;
                queue.jobs.push_front(std::move(retry));
                if (editor) editor->status(message_part(job->recovery_error) + msg_id(" F10: retry."), true);
            }
            arrivals_.push_back(std::move(job));
        } else if (job->op == Operation::ClearSession) {
            clearing_ = false;
            if (editor) editor->status("Saved session cleared.");
        }
    } else if (job->op == Operation::RecoverProfile) {
        if (editor && job->profile.published.filesystem) editor->status("Profile publication recovered.");
    } else if (job->op == Operation::LoadPreferences) {
        if (!job->discard_profile && !saving_preferences_) {
            preferences_ = job->preferences;
            for (auto &tab : tabs_) tab->refresh_defaults(false);
        }
    } else if (&queue == &defaults_queue_) {
        preferences_ = job->preferences;
        saving_preferences_ = false;
        for (auto &tab : tabs_) tab->refresh_defaults(false);
        if (editor) editor->status(job->discard_profile ? "Local defaults discarded." : "Account defaults saved.");
    } else if (!job->discard_profile) {
        if (auto *owner = source(job->owner)) owner->complete(std::move(job));
    } else if (editor) editor->status("Pending operation discarded.");
    advance_profile(queue);
    if (waiting_profile_ && editor && editor->id_ == waiting_profile_) drain_profile(*editor);
}

void EditorTabs::drain_profile(Editor &editor) {
    waiting_profile_ = editor.id_;
    for (auto *queue : {&session_queue_, &defaults_queue_, &history_queue_, &archive_queue_})
        if (queue->active) return;
    waiting_profile_ = 0;
    if (editor.revision_ != editor.closing_revision_) {
        committing_ = editor.closing_ = false;
        return editor.status("New edits kept. Window remains open.");
    }
    if (!defaults_queue_.jobs.empty() || !history_queue_.jobs.empty() || !archive_queue_.jobs.empty() ||
        !session_queue_.jobs.empty())
        return review_profile(true);
    if (editor.keep_review_ && editor.conflict_) {
        editor.cancel_recovery();
        editor.publish(true);
    } else editor.retire_session();
}

void EditorTabs::review_profile(bool closing) {
    auto *editor = window_.editor;
    if (!editor) return;
    bool window_close = committing_;
    if (closing) committing_ = editor->closing_ = false; // Cancel keeps both queues and buffer.
    for (auto *queue : {&session_queue_, &defaults_queue_, &history_queue_, &archive_queue_}) {
        if (queue->active || queue->jobs.empty()) continue;
        auto &job = *queue->jobs.front();
        auto resolve = [this, queue, closing, window_close, editor](bool discard) {
            auto &pending = *queue->jobs.front();
            pending.error.clear();
            pending.discard_profile = discard;
            if (pending.op == Operation::LoadSession && !discard) restoring_ = true;
            if (closing && editor == window_.editor && editor->revision_ == editor->closing_revision_) {
                committing_ = window_close;
                editor->closing_ = true;
                waiting_profile_ = editor->id_;
            }
            advance_profile(*queue);
        };
        bool keep = job.session || job.op == Operation::RecoverProfile || job.op == Operation::LoadPreferences;
        editor->dialog_->present("Pending account change", message_part(job.error) + (keep ?
            msg_id("\nStop retries to leave recovery files on disk.") :
            msg_id("\nDiscard stops retries. Already published data may remain on disk.")),
            "Retry", [resolve]() { resolve(false); }, keep ? "Stop retries" : "Discard", [resolve]() { resolve(true); });
        return;
    }
    editor->status("No pending profile errors.");
}

bool EditorTabs::shortcut(XKeyEvent key) {
    if (reviewing_formats()) {
        if (XLookupKeysym(&key, 0) != XK_Escape) return false;
        finish_formats(false);
        return true;
    }
    if (managing_workspaces()) {
        if (XLookupKeysym(&key, 0) != XK_Escape) return false;
        spaces_->back->on_click();
        return true;
    }
    if (reviewing_disk()) {
        if (XLookupKeysym(&key, 0) != XK_Escape) return false;
        finish_disk(false);
        return true;
    }
    if (reviewing_clipboard()) {
        if (XLookupKeysym(&key, 0) != XK_Escape) return false;
        close_clipboard(false);
        return true;
    }
    if (repairing()) {
        if (XLookupKeysym(&key, 0) != XK_Escape) return false;
        finish_repair(false);
        return true;
    }
    if (reviewing_batch()) {
        if (XLookupKeysym(&key, 0) != XK_Escape) return false;
        if (selection_->is_visible()) select_saves(true);
        else cancel_batch(false);
        return true;
    }
    if (collecting()) {
        if (XLookupKeysym(&key, 0) != XK_Escape) return false;
        if (collection_->confirm->is_visible()) collection_->confirm->dismiss();
        else cancel_collection();
        return true;
    }
    auto *editor = window_.editor;
    if (editor && editor->conflict_ && editor->review_->is_visible() && !editor->review_->publishing() && (key.state & ControlMask) &&
        XLookupKeysym(&key, 0) == XK_w) editor->end_review();
    if (!editor || editor->modal()) return false;
    if (editor->clipboard_generation_ == editor->generation_ && XLookupKeysym(&key, 0) == XK_Escape) {
        editor->cancel_clipboard_compare();
        editor->status("Buffer kept. Shift+F7 to compare again.");
        return true;
    }
    if (editor->exporting_ && XLookupKeysym(&key, 0) == XK_Escape) {
        editor->cancel_export();
        return true;
    }
    const bool ctrl = key.state & ControlMask;
    if (ctrl && (key.state & ShiftMask) && !(key.state & Mod1Mask) && XLookupKeysym(&key, 0) == XK_k) {
        editor->open_in_calc();
        return true;
    }
    if (ctrl && (key.state & Mod1Mask) && !(key.state & ShiftMask) && XLookupKeysym(&key, 0) == XK_o) {
        open_clipboard();
        return true;
    }
    if (!ctrl && !(key.state & Mod1Mask) && XLookupKeysym(&key, 0) == XK_F4 && !editor->positions_.empty()) {
        const size_t count = editor->positions_.size();
        editor->visit_position((editor->position_index_ + (key.state & ShiftMask ? count - 1 : 1)) % count);
        return true;
    }
    if (XLookupKeysym(&key, 0) == XK_F2) {
        if (ctrl && !(key.state & ShiftMask)) toggle_bookmark();
        else bookmarks(ctrl ? 0 : (key.state & ShiftMask) ? -1 : 1);
        return true;
    }
    const bool readonly = editor->document_->preview && window_.focused_widget() == editor->text_.get();
    if (!ctrl && !readonly) return false;
    auto sym = XLookupKeysym(&key, 0);
    if (ctrl && (key.state & Mod1Mask) && (sym == XK_z || sym == XK_y)) {
        replace_group(nullptr, sym == XK_y || (key.state & ShiftMask));
        return true;
    }
    if (readonly) {
        if (sym == XK_BackSpace || sym == XK_Delete || sym == XK_Return || sym == XK_KP_Enter ||
            ((key.state & Mod1Mask) && (sym == XK_Up || sym == XK_Down))) return true;
        if (!ctrl) return sym < 0xff00 || (sym >= XK_KP_Multiply && sym <= XK_KP_9);
        if (sym == XK_x || sym == XK_v || sym == XK_d || sym == XK_k || sym == XK_z || sym == XK_y) return true;
    }
    if (editor->document_->preview && (sym == XK_Page_Up || sym == XK_Page_Down)) {
        editor->page(sym == XK_Page_Up);
        return true;
    }
    if (editor->document_->preview && sym == XK_e && !(key.state & (Mod1Mask | ShiftMask))) editor->edit_fragment();
    else if (sym == XK_s && (key.state & Mod1Mask) && !(key.state & ShiftMask)) save_all();
    else if (sym == XK_r && (key.state & Mod1Mask) && !(key.state & ShiftMask)) {
        if (batch_ != Batch::Idle || blocked() || restoring_ || (rescue_picker_ && rescue_picker_->is_visible())) return true;
        rescue_picker_ = std::make_shared<FilePicker>("Open interrupted rescue folder", false, "", &window_);
        rescue_picker_->choose_directory().connect([this](const std::string &path, file_version_t parent) {
            auto job = std::make_unique<FileJob>(Operation::LoadBatch, 0, 0);
            job->batch = std::make_shared<SaveBatch>();
            job->batch->portable = job->batch->rescue_only = true;
            job->batch->rescue_folder = path;
            job->batch->rescue_parent = parent;
            io_.submit(std::move(job));
        });
        rescue_picker_->show();
    }
    else if (sym == XK_Tab || sym == XK_ISO_Left_Tab) cycle(key.state & ShiftMask);
    else if (sym == XK_t && (key.state & ShiftMask)) reopen_last();
    else if (sym == XK_t) add();
    else if (sym == XK_w) close_->on_click();
    else if ((sym == XK_z || sym == XK_y) && window_.focused_widget() == editor->text_.get())
        editor->history(sym == XK_y || (key.state & ShiftMask));
    else return false;
    return true;
}

// One ordered queue keeps both halves of a cross-directory move together,
// even when the destination tab is inactive or several tabs share a folder.
std::vector<Relocation> EditorTabs::folder_tabs(const std::string &from) {
    std::vector<Relocation> items;
    for (const auto &tab : tabs_) for (const auto &folder : tab->folders_) {
        if (folder.path != from || tab->closing_) continue;
        Relocation item{};
        item.slot = tab->id_;
        item.generation = tab->generation_;
        item.original.pending = tab->document_;
        item.original.path = tab->document_->path;
        item.root_id = folder.id;
        items.push_back(std::move(item));
        break;
    }
    return items;
}

void EditorTabs::observe_folder(const inotify_event &event, std::string_view leaf) {
    if (!event.cookie || !(event.mask & IN_MOVE)) return;
    std::string path;
    for (const auto &tab : tabs_) for (const auto &folder : tab->folders_) {
        if (folder.wd != event.wd) continue;
        auto name = folder.path + (folder.path == "/" ? "" : "/") + std::string(leaf);
        if (!path.empty() && path != name) return; // Ambiguous watch alias.
        path = std::move(name);
    }
    if (path.empty()) return;
    if (event.mask & IN_MOVED_FROM) {
        for (auto &tab : tabs_) for (const auto &folder : tab->folders_) {
            if (folder.path != path) continue;
            tab->lost_folder_ = path;
            tab->folder_cookie_ = event.cookie;
            tab->reset_move();
            tab->check_disk();
            break;
        }
        return;
    }
    std::string from;
    for (auto &tab : tabs_) if (tab->folder_cookie_ == event.cookie) {
        from = tab->lost_folder_;
        tab->folder_cookie_ = 0;
    }
    if (from.empty()) return;
    auto job = std::make_unique<FileJob>(Operation::FollowRename, 0, 0);
    job->automatic = true;
    job->path = from;
    job->new_folder = path;
    job->relocations = folder_tabs(from);
    if (!job->relocations.empty()) io_.submit(std::move(job));
}

void EditorTabs::finish_folder(FileJob &job) {
    if (!job.automatic && (!repairing() || !repair_->live || repair_->serial != job.generation)) return;
    bool ready = batch_ == Batch::Idle && !restoring_ && !committing_ && (watch_fd_ < 0 || drain_events());
    std::vector<Relocation *> valid;
    for (auto &item : job.relocations) {
        auto *tab = source(item.slot);
        if (!ready || !item.rebound || !tab || tab->document_ != item.original.pending ||
            tab->generation_ != item.generation || tab->saving_ || (job.automatic && tab->modal()) ||
            !item.current(job.automatic ? &item.change : nullptr)) continue;
        if (std::any_of(tabs_.begin(), tabs_.end(), [&](const auto &other) {
                return other.get() != tab && other->document_->path == item.path;
            })) continue;
        valid.push_back(&item);
    }
    if (!job.automatic) {
        repair_->publishing(false);
        if (valid.size() != job.relocations.size()) {
            repair_->invalidate_preview();
            repair_->message = "Files or tabs changed. Preview again before updating.";
            repair_->update();
            return;
        }
    }
    for (auto *item : valid) {
        auto *tab = source(item->slot);
        // File-manager windows keep the ordinary startup layout separately.
        // Move only a saved view that belongs to this exact disk snapshot.
        auto rebind_view = [&](SessionTab &view) {
            if (view.path != item->original.path || !view.base.same_object(item->original.base) ||
                view.base.hash != item->original.base.hash) return;
            view = view.relocated(item->path, item->original.base, true);
            marks_active_ = true;
        };
        for (auto &[index, view] : skipped_views_) rebind_view(view);
        for (auto &view : archived_marks_) rebind_view(view);
        ++tab->generation_;
        tab->adopt_move(std::move(item->rebound), item->change, job.requested_at, true);
    }
    if (!job.automatic) finish_repair(false);
    if (!valid.empty()) checkpoint();
}

int EditorTabs::watch_parent(const std::string &path, bool direct) {
    if (watch_fd_ < 0) {
        watch_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (watch_fd_ < 0) return -1;
        Application::instance()->watch_fd(watch_fd_, [this]() { drain_events(); });
    }
    // Ancestors only need move notifications. Never narrow a shared watch
    // that also serves as another document's immediate parent.
    uint32_t mask = IN_ONLYDIR | IN_MASK_ADD | IN_MOVE | IN_DELETE_SELF | IN_MOVE_SELF;
    if (direct) mask |= IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE;
    return inotify_add_watch(watch_fd_, path.c_str(), mask);
}

void EditorTabs::release_watch(int wd) {
    for (auto &tab : tabs_) for (auto &folder : tab->folders_) if (folder.wd == wd) return;
    inotify_rm_watch(watch_fd_, wd);
    for (auto &tab : tabs_) if (tab->move_watch_ == wd) {
        tab->reset_move();
        tab->check_disk();
    }
}

bool EditorTabs::drain_events() {
    auto invalidate = [this]() {
        Application::instance()->unwatch_fd(watch_fd_);
        close(watch_fd_);
        watch_fd_ = -1;
        for (auto &tab : tabs_) {
            tab->watch_id_ = -1;
            for (auto &folder : tab->folders_) folder.wd = -1;
            tab->folder_cookie_ = 0;
            tab->reset_move();
            tab->check_disk();
        }
        return false;
    };
    alignas(inotify_event) char bytes[4096];
    for (int batch = 0; batch < 8; ++batch) {
        ssize_t n = read(watch_fd_, bytes, sizeof(bytes));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return true;
        if (n <= 0) return invalidate();
        size_t remaining = static_cast<size_t>(n);
        while (remaining) {
            if (remaining < sizeof(inotify_event)) return invalidate();
            inotify_event event;
            const char *start = bytes + n - remaining;
            std::memcpy(&event, start, sizeof(event));
            if (event.len > remaining - sizeof(event) || (event.mask & IN_Q_OVERFLOW)) return invalidate();
            remaining -= sizeof(event) + event.len;
            auto owner = std::find_if(tabs_.begin(), tabs_.end(), [&](const auto &tab) {
                return tab->watch_id_ >= 0 && tab->watch_id_ == event.wd;
            });
            if (event.mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT)) {
                for (auto &tab : tabs_) for (auto &folder : tab->folders_) if (folder.wd == event.wd) {
                    if (event.mask & IN_MOVE_SELF) tab->lost_folder_ = folder.path;
                    tab->detach_watch();
                    tab->check_disk();
                    break;
                }
                continue;
            }
            const char *name = start + sizeof(event);
            std::string_view leaf(name, strnlen(name, event.len));
            if (!event.len) {
                for (auto &tab : tabs_) if (tab->watch_id_ == event.wd || tab->move_watch_ == event.wd) {
                    tab->reset_move();
                    tab->check_disk();
                }
            } else if (leaf.empty() || leaf.size() == event.len || leaf == "." || leaf == ".." ||
                       leaf.find('/') != leaf.npos) return invalidate();
            else if (event.mask & IN_ISDIR) observe_folder(event, leaf);
            else if (owner != tabs_.end()) for (auto &tab : tabs_) tab->observe_entry(event, leaf, **owner);
        }
    }
    return false;
}

// Other editor windows may outlive this one. Keep reaping dispatchers without
// retaining the closed window or blocking the UI on terminal startup.
static void reap_dispatcher(pid_t pid) {
    auto result = waitpid(pid, nullptr, WNOHANG);
    if (!result || (result < 0 && errno == EINTR))
        Application::instance()->set_timeout(100, [pid] { reap_dispatcher(pid); });
}

void EditorTabs::shutdown() {
    if (reveal_timer_) Application::instance()->cancel_timer(std::exchange(reveal_timer_, 0));
    if (reveal_pid_) reap_dispatcher(std::exchange(reveal_pid_, 0));
    if (launcher_timer_) Application::instance()->cancel_timer(std::exchange(launcher_timer_, 0));
    for (auto &launcher : launchers_) reap_dispatcher(launcher.pid);
    launchers_.clear();
    if (clipboard_scan_) clipboard_scan_->cancelled = true;
    X11Backend::instance().cancel_pastes(clipboard_.get());
    if (!tabs_.empty()) checkpoint();
    window_.set_file_drop_handler({});
    window_.set_close_guard({});
    window_.review_disk = {};
    window_.editor = nullptr;
    if (retry_) Application::instance()->cancel_timer(retry_);
    Application::instance()->unwatch_fd(io_.fd());
    for (auto &tab : tabs_) tab->shutdown();
    if (watch_fd_ >= 0) {
        Application::instance()->unwatch_fd(watch_fd_);
        close(watch_fd_);
        watch_fd_ = -1;
    }
    io_.stop();
}

bool EditorTabs::blocked() const {
    auto *tab = window_.editor;
    return committing_ || !tab || tab->closing_ || tab->modal() ||
           (tab->recovery_review_ && tab->recovery_review_ == tab->generation_) ||
           (tab->saving_ && (tab->may_confirm_ || tab->pending_.action == Editor::Transition::Close ||
                             tab->pending_.action == Editor::Transition::Window));
}

void EditorTabs::track_launcher(pid_t pid, unsigned long owner, Launcher app) {
    // Reap children even when the originating tab is gone.
    launchers_.push_back({pid, owner, app});
    if (launcher_timer_) return;
    launcher_timer_ = Application::instance()->set_interval(100, [this]() {
        for (auto it = launchers_.begin(); it != launchers_.end();) {
            int code{};
            pid_t result = waitpid(it->pid, &code, WNOHANG);
            if (!result || (result < 0 && errno == EINTR)) { ++it; continue; }
            if (it->app == Launcher::Calc) {
                if (auto *tab = source(it->owner)) {
                    if (result < 0 || !WIFEXITED(code)) tab->status("SzpontCalc did not exit normally.", true);
                    else if (WEXITSTATUS(code) == SzpontDesktop::DocumentLaunch::stale_result)
                        tab->status("File or folder changed. Review before importing again.", true);
                    else if (WEXITSTATUS(code) == 127) tab->status("Cannot start SzpontCalc.", true);
                    else if (WEXITSTATUS(code)) tab->status("SzpontCalc reported an error.", true);
                }
            } else for (auto &tab : tabs_) {
                if (tab->id_ != it->owner || !tab->nano_watch_ || tab->nano_watch_->launcher != it->pid) continue;
                tab->nano_watch_->launcher = 0;
                if (result > 0 && WIFEXITED(code) && WEXITSTATUS(code))
                    tab->finish_nano("Cannot launch nano. Check the file and terminal.");
                break;
            }
            it = launchers_.erase(it);
        }
        bool pending = !launchers_.empty();
        for (auto &tab : tabs_) {
            auto &watch = tab->nano_watch_;
            if (!watch || watch->launcher) continue;
            if (watch->fd >= 0) tab->poll_nano();
            // Untitled tabs have no disk monitor. Retry after a tab switch,
            // modal dialog or a revision change during the worker read.
            if (watch->transfer && watch->finished) tab->reconcile_nano(true);
            pending = pending || watch->fd >= 0 || watch->transfer;
        }
        if (!pending) Application::instance()->cancel_timer(std::exchange(launcher_timer_, 0));
    });
}

void EditorTabs::add(std::optional<Buffer> fragment, bool recovered, std::shared_ptr<RecoveryStore> nano) {
    if (!tabs_.empty() && blocked()) return;
    if (fragment && tabs_.size() >= session_limit)
        return window_.editor->status("Tab limit reached. Close a tab and retry.", true);
    if (!tabs_.empty()) placeholder_ = false;
    auto tab = std::make_shared<Editor>(window_, *this, ++serial_, buffer_budget_);
    tab->refresh_defaults(saving_preferences_);
    tab->tab_->on_click.connect([this, id = serial_]() {
        if (blocked()) return;
        for (size_t i = 0; i < tabs_.size(); ++i)
            if (tabs_[i]->id_ == id) return activate(i);
    });
    add_child(tab->tab_);
    add_child(tab);
    tabs_.push_back(tab);
    activate(tabs_.size() - 1);
    if (!fragment) return tab->status(msg_id("New document — ") + tab->buffer_.format());
    if (recovered) {
        auto blank = std::make_shared<Document>();
        blank->recovered = true; // Require a new destination even for an empty version.
        tab->document_ = std::move(blank);
    }
    // Keep the fresh tab's empty baseline, save destination and recovery lease.
    tab->buffer_ = std::move(*fragment);
    tab->text_->set_text(tab->buffer_.text); // Fires changed() like a manual edit.
    tab->cancel_recovery();
    tab->publish(false, std::move(nano));
    tab->status(msg_id("Unsaved copy — ") + tab->buffer_.format() + msg_id(" · Ctrl+S to choose a file"));
}

Editor *EditorTabs::source(unsigned long id) const {
    for (const auto &tab : tabs_) if (tab->id_ == id && !tab->closing_) return tab.get();
    return nullptr;
}

void EditorTabs::choose_source(Editor &target) {
    if (blocked() || target.saving_ || window_.editor != &target) return;
    target.cancel_clipboard_compare();
    ++target.generation_;
    auto &panel = *target.recents_;
    panel.sources = {0, 0, 0};
    std::vector<ListEntry> rows{{msg_id("Choose a file…"), msg_id("Read an independent snapshot"), ":file"},
                                {msg_id("Review patch…"), msg_id("Apply selected unified diff hunks to open documents"), ":file"},
                                {msg_id("Clipboard → document"), msg_id("Compare the entire buffer with copied text"), ":file"}};
    const auto view = target.text_->view_state();
    if (view.anchor != view.cursor) {
        rows.push_back({msg_id("Clipboard → selection"), msg_id("Compare only the selected text"), ":file"});
        panel.sources.push_back(0);
    }
    for (const auto &tab : tabs_) {
        if (tab.get() == &target || tab->closing_ || tab->document_->preview) continue;
        auto path = tab->document_->path;
        for (char &c : path) if (static_cast<unsigned char>(c) < 32) c = ' ';
        auto name = path.empty() ? msg_id("Untitled ") + std::to_string(tab->id_) : path.substr(path.rfind('/') + 1);
        rows.push_back({(tab->dirty() ? "* " : "") + name, path, ":file"});
        panel.sources.push_back(tab->id_);
    }
    panel.show_rows(std::move(rows), false, true);
}

void EditorTabs::link_split(unsigned long id, const Destination &original) {
    invalidate_source(id);
    for (auto &tab : tabs_) {
        if (tab->id_ == id) continue;
        if (tab->document_->path == original.path || same_file(tab->document_->identity, original.expected)) {
            tab->cancel_autosave();
            tab->check_disk();
        }
    }
}

void EditorTabs::invalidate_source(unsigned long id) {
    auto &collection = collection_->plan;
    if (collection.progress && collection.positions.count(id)) {
        auto running = ExportProgress::Running;
        collection.progress->state.compare_exchange_strong(running, ExportProgress::Cancelled);
    }
    for (auto &tab : tabs_) {
        if (tab->deferred_ && tab->deferred_->source_tab == id) {
            tab->deferred_.reset();
            tab->status("Source changed or closed. Compare again (Shift+F7).", true);
        }
        if (tab->review_->uses_source(id)) {
            tab->end_review();
            tab->status("Source changed or closed. Compare again (Shift+F7).", true);
        }
    }
}

void EditorTabs::cycle(bool backwards) {
    if (!blocked()) activate((active_ + (backwards ? tabs_.size() - 1 : 1)) % tabs_.size());
}

void EditorTabs::activate(size_t index, bool resume) {
    bool switched = window_.editor && active_ != index;
    if (switched && window_.editor->clipboard_generation_) {
        auto &previous = *window_.editor;
        if (previous.clipboard_generation_ == previous.generation_)
            previous.status("Buffer kept. Shift+F7 to compare again.");
        previous.cancel_clipboard_compare();
    }
    active_ = index;
    window_.editor = tabs_[index].get();
    for (size_t i = 0; i < tabs_.size(); ++i) {
        tabs_[i]->set_visible(i == index);
        tabs_[i]->tab_->set_accent(i == index);
    }
    arrange(bounds());
    auto &tab = *tabs_[index];
    tab.title();
    tab.focus_editor();
    tab.check_disk();
    if (resume && tab.deferred_) tab.complete(std::move(tab.deferred_));
    if (switched && resume && !tab.document_->path.empty()) checkpoint();
    update();
}

void EditorTabs::translate(bool language_changed) {
    if (!language_changed) {
        for (auto &tab : tabs_) tab->refresh_archive();
        return;
    }
    translate_controls(*this);
    // Reusable overlays live outside the widget tree between presentations.
    Widget *panels[] = {spaces_.get(), disk_.get(), clipboard_.get(), collection_.get(),
                        repair_.get(), selection_.get(), batch_review_.get()};
    for (auto *panel : panels) if (!panel->parent()) translate_controls(*panel);
    for (auto &tab : tabs_) {
        tab->title();
        tab->refresh_archive();
    }
    arrange(bounds());
    update();
}

void EditorTabs::arrange(Rect bounds) {
    Widget::arrange(bounds);
    if (tabs_.empty()) return;
    const int row = ThemeManager::instance().control_height(), gap = ui_px(4);
    const bool compact = width() < ui_px(830);
    const int action = ui_px(batch_ == Batch::Idle ? (compact ? 76 : 178) : 96);
    const int disk_width = ui_px(compact ? 64 : 120);
    if (batch_ == Batch::Idle) save_all_->set_text(compact ? "Save All" : "Save All (Ctrl+Alt+S)");
    disk_button_->set_text(compact ? "Disk…" : "Disk (Ctrl+F7)");
    disk_button_->set_visible(batch_ == Batch::Idle);
    const int extra = ui_px(58) + gap;
    const int list_action = export_tabs_->is_visible() ? ui_px(110 + 144) + disk_width + 3 * gap : 0;
    const int controls = action + gap + list_action + (skip_->is_visible() ? extra + ui_px(86) + gap : 0) + (stop_->is_visible() ? extra : 0);
    const int space = std::max(1, width() - 2 * row - ui_px(68) - 4 * gap - controls);
    const size_t count = std::min(tabs_.size(), size_t(std::max(1, space / ui_px(128))));
    const size_t first = std::min(active_ > count / 2 ? active_ - count / 2 : 0, tabs_.size() - count);
    previous_->set_bounds({gap, gap, row, row});
    next_->set_bounds({row + 2 * gap + space, gap, row, row});
    int x = 2 * row + 3 * gap + space;
    save_all_->set_bounds({x, gap, action, row});
    x += action + gap;
    if (list_action) {
        export_tabs_->set_bounds({x, gap, ui_px(110), row});
        clipboard_button_->set_bounds({x + ui_px(110) + gap, gap, ui_px(144), row});
        disk_button_->set_bounds({x + ui_px(254) + 2 * gap, gap, disk_width, row});
    }
    x += list_action;
    if (rescue_->is_visible()) {
        rescue_->set_bounds({x, gap, ui_px(86), row});
        x += ui_px(86) + gap;
    }
    for (auto button : {skip_, stop_}) {
        if (!button->is_visible()) continue;
        button->set_bounds({x, gap, extra - gap, row});
        x += extra;
    }
    close_->set_bounds({x, gap, ui_px(68), row});
    for (size_t i = 0; i < tabs_.size(); ++i) {
        auto &button = tabs_[i]->tab_;
        bool visible = i >= first && i < first + count;
        button->set_visible(visible);
        if (visible) {
            int w = space / int(count);
            button->set_bounds({row + 2 * gap + int(i - first) * w, gap, std::max(1, w - gap), row});
        }
    }
    int bottom = height();
    if (results_) {
        int w = std::min(ui_px(140), (width() - 6 * gap) / 5);
        int left = gap;
        for (auto button : {visit_, toggle_, include_marks_, apply_, export_positions_, dismiss_}) {
            if (!button->is_visible()) continue;
            button->set_bounds({left, bottom - row - gap, w, row});
            left += w + gap;
        }
        bottom -= row + 2 * gap;
        int list = std::min(ui_px(184), height() / 4);
        matches_->set_bounds({gap, bottom - list, width() - 2 * gap, list});
        bottom -= list;
    }
    tabs_[active_]->arrange({0, row + gap, width(), std::max(0, bottom - row - gap)});
    if (collecting()) collection_->arrange({0, 0, width(), height()});
    if (reviewing_clipboard()) clipboard_->arrange({0, 0, width(), height()});
    if (selection_->is_visible()) selection_->arrange({0, 0, width(), height()});
    if (batch_review_->is_visible()) batch_review_->arrange({0, 0, width(), height()});
    if (reviewing_disk()) disk_->arrange({0, 0, width(), height()});
    if (reviewing_formats()) formats_->arrange({0, 0, width(), height()});
    if (repairing()) repair_->arrange({0, 0, width(), height()});
    if (managing_workspaces()) spaces_->arrange({0, 0, width(), height()});
}

bool EditorTabs::ready_for_file_list() {
    if (blocked() || batch_ != Batch::Idle || restoring_) return false;
    for (const auto &tab : tabs_) {
        if (tab->saving_ || tab->closing_ || tab->page_cancel_ ||
            (tab->interactive_ && tab->interactive_->first == tab->generation_)) {
            window_.editor->status("Wait for pending document operations.", true);
            return false;
        }
    }
    return true;
}

void EditorTabs::show_workspaces() {
    if (!ready_for_file_list() || searching_) return;
    add_child(spaces_);
    spaces_->set_visible(true);
    spaces_->name->set_text("");
    window_.set_focus_scope(spaces_.get());
    arrange(bounds());
    workspace_action(WorkspaceAction::List);
}

void EditorTabs::hide_workspaces() {
    window_.set_focus_scope(nullptr);
    spaces_->set_visible(false);
    remove_child(spaces_);
    spaces_->model = {};
    spaces_->reviewing = false;
    spaces_->list->set_entries({});
    window_.editor->focus_editor();
    update();
}

bool EditorTabs::can_replace_workspace() const {
    return batch_ == Batch::Idle && !searching_ && !restoring_ && !reading_selection_ && queued_opens_.empty() &&
        std::none_of(tabs_.begin(), tabs_.end(), [](const auto &tab) {
            return tab->dirty() || tab->saving_ || tab->closing_ || tab->nano_watch_ || tab->exporting_ ||
                   tab->page_cancel_ || tab->deferred_ || tab->interactive_ || tab->document_->publication_barrier;
        });
}

void EditorTabs::workspace_action(WorkspaceAction action, bool confirmed) {
    using A = WorkspaceAction;
    auto &panel = *spaces_;
    if (panel.busy || !managing_workspaces()) return;
    auto &model = panel.model;
    int i = panel.list->selected();
    if (!panel.reviewing && action != A::List && action != A::Create) {
        if (i < 0 || size_t(i) >= model.names.size()) return;
        model.name = model.names[i];
    }
    panel.pending.reset();
    if (action == A::Replace && !can_replace_workspace())
        return panel.show("Finish pending operations and Save All (Ctrl+Alt+S) before replacing.");
    if ((action == A::Append || action == A::Replace) &&
        std::none_of(model.rows.begin(), model.rows.end(), [](const auto &r) { return r.selected; }))
        return panel.show("Select documents first.");
    if (!confirmed && (action == A::Replace || action == A::Erase || action == A::Update)) {
        panel.pending = action;
        panel.show(msg_id(action == A::Replace ? "Close current tabs and restore selection?" :
                                  action == A::Erase ? "Delete workspace and its private drafts?" :
                                  "Replace saved tabs and drafts with current tabs?") + "  " + model.name);
        panel.cancel->set_focus();
        return;
    }
    if (action == A::List || action == A::Preview) model.rows.clear();
    if (action == A::Create || action == A::Rename) model.target = panel.name->text();
    if (action == A::Create || action == A::Update) {
        model.rows.clear();
        for (auto &tab : tabs_) {
            const auto &doc = tab->document_;
            if (doc->unresolved || doc->sync_pending || tab->saving_ || tab->closing_)
                return panel.show("Wait for pending document operations.");
            auto &row = model.rows.emplace_back();
            auto &text = *tab->text_;
            row.view = {doc->path, tab->global_line(), tab->global_column(), tab.get() == window_.editor,
                        text.word_wrap(), text.line_numbers()};
            if (!doc->path.empty()) row.view.pending = doc;
            if (!doc->preview) {
                row.view.selection = text.view_state();
                tab->bookmarks_.save(row.view, tab->buffer_.text);
                if (tab->dirty() || doc->path.empty()) row.draft = tab->buffer_;
            }
        }
    }
    panel.busy = true;
    panel.show("Checking workspace…");
    model.action = action;
    auto job = std::make_unique<FileJob>(Operation::SearchTabs, 0, 0);
    job->search = std::make_shared<WorkspaceTask>(std::move(model));
    io_.submit(std::move(job));
}

void EditorTabs::finish_workspace(WorkspaceTask &task) {
    using A = WorkspaceAction;
    auto &panel = *spaces_;
    panel.busy = false;
    auto &model = panel.model;
    model = std::move(task);
    auto action = model.action;
    if (action == A::List) panel.reviewing = false;
    if (action == A::Preview && model.error.empty()) panel.reviewing = true;
    if (!panel.reviewing) model.rows.clear();
    if (!model.error.empty()) {
        for (auto &row : model.rows) row.prepared.reset();
        return panel.render(panel.list->selected(), model.error);
    }
    if (action == A::Preview || action == A::Locate) {
        for (auto &row : model.rows) {
            row.live = !row.view.path.empty() && std::any_of(tabs_.begin(), tabs_.end(), [&](const auto &tab) {
                const auto &doc = *tab->document_;
                return doc.path == row.view.path || (row.observed && doc.version.filesystem &&
                       doc.version.filesystem == row.observed->version.filesystem && doc.version.inode == row.observed->version.inode &&
                       doc.version.generation == row.observed->version.generation);
            });
        }
        return panel.render(action == A::Locate ? int(model.slot) : 0);
    }
    if (action != A::Append && action != A::Replace) {
        auto key = action == A::Create || action == A::Rename ? model.target : model.name;
        auto found = std::find(model.names.begin(), model.names.end(), key);
        return panel.render(found == model.names.end() ? 0 : int(found - model.names.begin()));
    }
    const bool replace = action == A::Replace;
    if (replace && !can_replace_workspace()) return panel.show("Wait for pending document operations.");
    size_t count = replace ? 0 : tabs_.size();
    if (!replace && placeholder_ && !window_.editor->revision_ && !window_.editor->dirty() &&
        window_.editor->document_->path.empty()) --count;
    for (auto &row : model.rows) if (row.selected) {
        auto &doc = *row.prepared;
        if (!doc.path.empty() && (doc.inspect().change != DiskChange::Unchanged || (row.location && !row.location->current())))
            return panel.show("Source changed. Review again.");
        if (doc.path.empty() || replace || std::none_of(tabs_.begin(), tabs_.end(), [&](const auto &tab) {
            return tab->document_->path == doc.path || tab->document_->same_identity(doc);
        })) ++count;
    }
    if (count > session_limit) return panel.show("Tab limit reached. Close a tab and retry.");
    auto rows = std::move(model.rows);
    hide_workspaces();
    restoring_ = true;
    if (replace) {
        show_results(false);
        for (auto &tab : tabs_) {
            tab->shutdown();
            remove_child(tab->tab_);
            remove_child(tab);
        }
        tabs_.clear();
        window_.editor = nullptr;
        skipped_views_.clear();
        add();
        placeholder_ = true;
    }
    unsigned long selected = 0;
    for (auto &row : rows) if (row.selected) {
        auto &doc = *row.prepared;
        auto &view = row.view;
        auto live = std::find_if(tabs_.begin(), tabs_.end(), [&](const auto &tab) {
            return !doc.path.empty() && (tab->document_->path == doc.path || tab->document_->same_identity(doc));
        });
        if (live != tabs_.end()) {
            if (view.active || !selected) selected = (*live)->id_;
            continue;
        }
        auto &tab = destination();
        ++tab.generation_;
        const bool draft = row.draft && !row.disk_only && (!row.conflict || row.copy);
        if (draft) {
            // As with ordinary recovery, require an explicit save before an
            // older workspace can become eligible for idle autosave.
            doc.recovered = true;
            tab.install(std::move(doc), &*row.draft, std::make_shared<RecoveryStore>());
            tab.cancel_recovery();
            tab.publish();
        } else tab.install(std::move(doc));
        tab.apply_view(view.wrap, view.numbers);
        tab.bookmarks_.restore(view, *tab.document_, tab.buffer_.text);
        if (tab.document_->preview) {
            tab.preview_status();
            if (view.line || view.column) tab.jump({view.line + 1, view.column + 1});
        } else {
            if (row.disk_only || (row.conflict && !draft)) tab.text_->set_cursor(view.line, view.column);
            else if (!view.selection || !tab.text_->restore_view(*view.selection)) tab.text_->set_cursor(view.line, view.column);
            tab.status(tab.buffer_.format());
        }
        if (view.active || !selected) selected = tab.id_;
    }
    for (size_t i = 0; i < tabs_.size(); ++i) if (tabs_[i]->id_ == selected) activate(i);
    restoring_ = false;
    checkpoint();
}

void EditorTabs::open_clipboard() {
    if (!ready_for_file_list()) return;
    add_child(clipboard_);
    clipboard_->set_visible(true);
    clipboard_->show("Reading clipboard…");
    arrange(bounds());
    window_.set_focus_scope(clipboard_.get());
    clipboard_->list->set_focus();
    // Read only the standard file offers, never acknowledge a cut transaction.
    X11Backend::instance().paste_data(window_.backend_handle(),
        {"application/x-szponter-file-v1", "x-special/gnome-copied-files", "text/uri-list"},
        [this](auto data) {
            if (!reviewing_clipboard() || window_.closed) return;
            if (!data) return clipboard_->show("No file list available. Copy files in Szponter first.");
            clipboard_->show("Checking clipboard documents…");
            clipboard_scan_ = std::make_shared<ClipboardScan>();
            clipboard_scan_->data = std::move(*data);
            for (const auto &tab : tabs_) clipboard_scan_->live.push_back(tab->document_->version);
            auto job = std::make_unique<FileJob>(Operation::SearchTabs, 0, 0);
            job->search = clipboard_scan_;
            io_.submit(std::move(job));
        }, clipboard_.get());
}

void EditorTabs::finish_clipboard(ClipboardScan &scan) {
    if (clipboard_scan_.get() != &scan || !reviewing_clipboard()) return;
    for (auto &entry : scan.entries) {
        if (!entry.problem.empty()) continue;
        for (const auto &tab : tabs_) {
            const auto &doc = *tab->document_;
            if (SzpontDesktop::DocumentLaunch::same_object(doc.version, entry.file.version)) {
                entry.note = tab->dirty() ? "Already open · Local edits" : "Already open";
                break;
            }
            if (doc.path == entry.file.path) entry.problem = "Replaced · Local buffer kept";
        }
    }
    clipboard_->show(std::move(scan.message), std::move(scan.entries));
    clipboard_scan_.reset();
}

void EditorTabs::close_clipboard(bool accept) {
    if (!reviewing_clipboard()) return;
    if (accept) {
        if (clipboard_->order.empty() || clipboard_->order.size() > session_limit) return;
        for (auto index : clipboard_->order) {
            auto job = std::make_unique<FileJob>(Operation::Open, 0, 0);
            job->picked = std::move(clipboard_->entries[index].file);
            queued_opens_.push_back({std::move(job), {}, true});
        }
    }
    clipboard_->set_visible(false);
    X11Backend::instance().cancel_pastes(clipboard_.get());
    if (clipboard_scan_) clipboard_scan_->cancelled = true;
    clipboard_scan_.reset();
    window_.set_focus_scope(nullptr);
    remove_child(clipboard_);
    clipboard_->show({});
    window_.editor->focus_editor();
    update();
    dispatch();
}

// Resolve again at dispatch: earlier items can open aliases, and a recovery
// or encoding prompt may have delayed this item since the review.
bool EditorTabs::activate_clipboard(const FilePicker::OpenFile &file) {
    for (size_t i = 0; i < tabs_.size(); ++i) {
        auto &doc = *tabs_[i]->document_;
        if (SzpontDesktop::DocumentLaunch::same_object(doc.version, file.version)) {
            if (ClipboardScan::current(file)) activate(i);
            else failed_opens_.push_back({msg_id("File or folder changed or unavailable"), display_path(file.path), ":file"});
            return true;
        }
        if (doc.path == file.path) {
            failed_opens_.push_back({msg_id("Document replaced. Local buffer kept."), display_path(file.path), ":file"});
            return true;
        }
    }
    return false;
}

void EditorTabs::reveal_active() {
    if (!blocked()) reveal_tabs({window_.editor->id_}, false);
}

void EditorTabs::reveal_tabs(const std::vector<unsigned long> &ids, bool overview) {
    if (reveal_ || collection_->revealing || ids.empty()) {
        if (!overview && window_.editor) window_.editor->status("Already locating documents…");
        return;
    }
    auto job = std::make_unique<FileJob>(Operation::Reveal, 0, 0);
    job->reveal = std::make_unique<RevealRequest>();
    for (auto id : ids) {
        auto *tab = source(id);
        const char *problem = !tab || tab->closing_ ? "Tab is no longer available" :
                              tab->conflict_ ? "Conflict needs review" :
                              tab->saving_ ? "Save in progress" : nullptr;
        job->reveal->entries.push_back({id, tab ? tab->document_ : nullptr, problem});
    }
    reveal_overview_ = overview;
    collection_->revealing = true;
    if (overview) {
        collection_->reveal_problems.clear();
        collection_->reveal_message = "Checking document locations…";
        collection_->refresh();
    } else window_.editor->status("Checking document location…");
    io_.submit(std::move(job));
}

void EditorTabs::launch_reveal(FileJob &job) {
    reveal_ = std::move(job.reveal);
    if (!job.error.empty()) return finish_reveal(job.error, true);
    if (!reveal_->ready) return finish_reveal("No documents to locate.", true);

    // The user can edit or switch tabs while the worker checks the paths.
    // Buffer edits are fine; a different binding or a new conflict is not.
    bool changed = false;
    for (auto &entry : reveal_->entries) {
        if (entry.problem) continue;
        auto *tab = source(entry.owner);
        if (tab && !tab->closing_ && !tab->conflict_ && !tab->saving_ && tab->document_ == entry.document) continue;
        entry.problem = "Tab changed while checking location";
        changed = true;
    }
    if (changed) {
        auto retry = std::make_unique<FileJob>(Operation::Reveal, 0, 0);
        retry->reveal = std::make_unique<RevealRequest>();
        retry->reveal->entries = std::move(reveal_->entries);
        reveal_.reset();
        return io_.submit(std::move(retry));
    }

    namespace Launch = SzpontDesktop::DocumentLaunch;
    char folder_arg[] = "--show-in-folder", files_arg[] = "--files0-from=-";
    char *argv[] = {const_cast<char *>(Launch::opener), folder_arg, files_arg, nullptr};
    const int input = reveal_->input;
    reveal_pid_ = fork();
    if (!reveal_pid_) {
        if (dup2(input, STDIN_FILENO) < 0) _exit(127);
        close(input);
        execv(Launch::opener, argv);
        _exit(127);
    }
    close(std::exchange(reveal_->input, -1));
    if (reveal_pid_ < 0) {
        reveal_pid_ = 0;
        return finish_reveal("Cannot start xdg-open.", true);
    }
    reveal_timer_ = Application::instance()->set_interval(100, [this]() {
        int code{};
        auto result = waitpid(reveal_pid_, &code, WNOHANG);
        if (!result || (result < 0 && errno == EINTR)) return;
        reveal_pid_ = 0;
        Application::instance()->cancel_timer(std::exchange(reveal_timer_, 0));
        if (result < 0 || !WIFEXITED(code)) return finish_reveal("File manager launch not confirmed.", true);
        using namespace SzpontDesktop::XdgCli;
        switch (WEXITSTATUS(code)) {
        case 0:
            return finish_reveal(msg_id("Sent to file manager: ") + std::to_string(reveal_->ready), false);
        case PartialLaunch:
        case Launch::partial_stale_result:
            return finish_reveal("Only some folders opened. Check the file manager.", true);
        case DocumentError:
        case Launch::stale_result:
            return finish_reveal("A file or folder changed or is unavailable.", true);
        case AssociationError:
            return finish_reveal("No file manager available for folders.", true);
        default:
            return finish_reveal("Could not show documents in the file manager.", true);
        }
    });
}

void EditorTabs::finish_reveal(std::string message, bool error) {
    size_t skipped = 0;
    const char *first_problem = nullptr;
    for (const auto &entry : reveal_->entries) {
        if (!entry.problem) continue;
        if (!skipped++) first_problem = entry.problem;
        if (reveal_overview_) collection_->reveal_problems[entry.owner] = entry.problem;
    }
    if (reveal_overview_) {
        if (skipped) message = msg_id("Skipped ") + std::to_string(skipped) + " · " + message_part(message);
        collection_->reveal_message = message;
    } else if (first_problem) message = first_problem;
    reveal_.reset();
    collection_->revealing = false;
    if (collecting() && !collection_->source && !collection_->plan.progress) collection_->refresh();
    if (window_.editor) window_.editor->status(std::move(message), error || skipped);
}

void EditorTabs::show_collection() {
    if (!ready_for_file_list()) return;
    add_child(collection_);
    collection_->set_visible(true);
    arrange(bounds());
    collection_->focus_list();
    check_collection();
}

void EditorTabs::hide_collection() {
    window_.set_focus_scope(nullptr);
    collection_->set_visible(false);
    remove_child(collection_);
    collection_->plan.tabs.clear();
    collection_->source.reset();
    import_stream_.clear();
    retrying_import_ = false;
    collection_->reveal_message.clear();
    collection_->reveal_problems.clear();
    collection_->set_preview({});
    window_.editor->focus_editor();
    update();
}

void EditorTabs::cancel_collection() {
    if (collection_->picker && collection_->picker->is_visible()) return;
    auto &plan = collection_->plan;
    if (plan.progress) {
        auto running = ExportProgress::Running;
        plan.progress->state.compare_exchange_strong(running, ExportProgress::Cancelled);
        return collection_->refresh(plan.progress->state == ExportProgress::Publishing ? "Publishing…" : "Cancelling…");
    }
    hide_collection();
    plan = {};
}

void EditorTabs::check_collection() {
    if (collection_->source) return scan_import(false);
    auto &plan = collection_->plan;
    plan.tabs.clear();
    plan.order.erase(std::remove_if(plan.order.begin(), plan.order.end(),
        [this](auto id) { return !source(id); }), plan.order.end());
    for (const auto &tab : tabs_)
        plan.tabs.push_back({tab->id_, tab->generation_, tab->revision_, tab->document_,
                             tab->dirty() || tab->document_->path.empty()});
    submit_collection();
}

void EditorTabs::submit_collection(std::optional<FilePicker::SaveTarget> target, uint64_t approved) {
    auto &plan = collection_->plan;
    if (plan.progress || !collecting()) return;
    // The panel owns focus and blocks edits, tab switches and autosave until
    // completion. Never let a stale preview authorize a different revision.
    if (target) {
        if (plan.tabs.size() != tabs_.size()) return collection_->refresh("Tabs changed. Refresh the preview before exporting.");
        for (const auto &entry : plan.tabs) {
            auto *tab = source(entry.owner);
            if (!tab || tab->generation_ != entry.generation || tab->revision_ != entry.revision ||
                tab->document_ != entry.document || tab->saving_ || (tab->dirty() && !entry.unsaved))
                return collection_->refresh("Tabs changed. Refresh the preview before exporting.");
        }
    }
    plan.progress = std::make_shared<ExportProgress>();
    auto job = std::make_unique<FileJob>(Operation::Collection, 0, 0);
    job->collection = std::make_unique<CollectionExport>(plan);
    if (target) job->approved_bytes = approved;
    job->selection = std::move(target);
    collection_->refresh(job->selection ? "Verifying and exporting… · Esc to cancel" : "Checking documents…");
    io_.submit(std::move(job));
}

void EditorTabs::finish_collection(FileJob &job) {
    auto &plan = collection_->plan;
    if (plan.progress != job.collection->progress) return;
    bool cancelled = plan.progress->state == ExportProgress::Cancelled;
    plan.progress.reset();
    if (cancelled || job.result == StoreResult::Saved) {
        hide_collection();
        window_.editor->status(cancelled ? "Export cancelled." : msg_id("Exported ") + std::to_string(plan.order.size()) +
            msg_id(" documents — ") + display_path(job.selection->path));
        plan = {};
        return;
    }
    plan.tabs = std::move(job.collection->tabs);
    collection_->refresh(job.error);
}

void EditorTabs::pick_collection(bool save) {
    auto &panel = *collection_;
    if (panel.plan.progress || (panel.picker && panel.picker->is_visible())) return;
    const bool positions = !panel.plan.positions.empty();
    panel.picker = std::make_shared<FilePicker>(save ? (positions ? (panel.plan.folder.empty() ? "Save absolute matches" : "Save relative matches") : "Export NUL-separated file list") :
        "Choose collection base folder", save, save ? (positions ? "matches.positions0" : "") : panel.plan.folder, &window_);
    if (!save) {
        panel.picker->choose_directory().connect([this](const std::string &path, file_version_t version) {
            collection_->plan.folder = path;
            collection_->plan.parent = version;
            check_collection();
        });
    } else {
        uint64_t bytes = 0;
        PositionsSize size(panel.plan.versioned);
        for (auto owner : panel.plan.order) {
            auto &tabs = panel.plan.tabs;
            auto it = std::find_if(tabs.begin(), tabs.end(), [owner](const auto &entry) { return entry.owner == owner; });
            if (it == tabs.end() || it->record.empty()) return panel.refresh("Refresh the preview before exporting.");
            if (positions) {
                if (!size.add(*it)) return panel.refresh("Select at most 4096 positions and 512 KiB. Remove documents or narrow the selection.");
                bytes = size.bytes;
            } else bytes += it->record.size() + 1;
        }
        panel.picker->set_save_requirements({bytes});
        panel.picker->on_save().connect([this, bytes, positions](const FilePicker::SaveTarget &target) {
            if (positions && (target.path.size() < 11 || target.path.compare(target.path.size() - 11, 11, ".positions0")))
                return collection_->refresh("Use a .positions0 file name for this collection.");
            if (!target.version) return submit_collection(target, bytes);
            collection_->confirm->present("Replace existing file?", display_path(target.path) +
                msg_id("\nThe collection will replace its contents."), "Replace", [this, target, bytes]() { submit_collection(target, bytes); });
        });
    }
    panel.picker->show();
}

void EditorTabs::save_collection() {
    auto &plan = collection_->plan;
    if (plan.progress || batch_ != Batch::Idle) return;
    for (auto owner : plan.order) {
        auto entry = std::find_if(plan.tabs.begin(), plan.tabs.end(),
                                  [owner](const auto &item) { return item.owner == owner; });
        if (entry != plan.tabs.end() && entry->unsaved)
            saves_.push_back({owner, entry->generation, entry->revision, entry->document});
    }
    if (saves_.empty()) return check_collection();
    hide_collection();
    collection_saves_ = true;
    start_saves();
}

void EditorTabs::pick_import() {
    auto &panel = *collection_;
    if (panel.plan.progress || (panel.picker && panel.picker->is_visible())) return;
    panel.picker = std::make_shared<FilePicker>(ui_text("Import files0, positions0 or SZGREP1"), false,
        panel.source ? panel.source->path : "", &window_,
        std::vector<FilePicker::Filter>{{"Document collections", {".files0", ".positions0", ".szgrep", ".szgrep1"}}});
    panel.picker->set_multiple(true);
    panel.picker->on_paths.connect([this](const auto &files) {
        if (!collecting() || collection_->plan.progress) return;
        if (files.size() != 1) return collection_->refresh("Choose exactly one collection.");
        if (!collection_->source) collection_->plan.folder.clear();
        collection_->set_preview({});
        import_stream_.clear();
        retrying_import_ = false;
        collection_->source = files.front();
        scan_import(false);
    });
    panel.picker->show();
}

void EditorTabs::scan_import(bool accepting, bool expand) {
    auto &panel = *collection_;
    if (!collecting() || panel.plan.progress || !panel.source) return;
    auto scan = std::make_shared<CollectionScan>();
    scan->source = *panel.source;
    scan->replay = import_stream_;
    scan->accepting = accepting;
    if (accepting) {
        if (panel.needs_scan()) return;
        scan->selection = panel.selected();
        if (scan->selection.files.empty()) return;
    } else {
        if (expand) {
            for (auto &folder : panel.preview.folders)
                if (panel.expanded.count(folder.path)) scan->folders.push_back(folder);
            scan->depth = panel.depth;
        }
        scan->base = panel.plan.folder;
        scan->directory = panel.plan.parent;
    }
    panel.plan.progress = scan->progress = std::make_shared<ExportProgress>();
    panel.refresh(accepting ? "Verifying selection…" : expand ? "Scanning folders… · Esc to cancel" : "Reading collection…");
    auto job = std::make_unique<FileJob>(Operation::SearchTabs, 0, 0);
    job->search = std::move(scan);
    io_.submit(std::move(job));
}

void EditorTabs::finish_import(CollectionScan &scan) {
    auto &panel = *collection_;
    if (!collecting() || panel.plan.progress != scan.progress) return;
    panel.plan.progress.reset();
    if (scan.progress->state == ExportProgress::Cancelled) {
        if (!scan.folders.empty() || scan.accepting) return panel.refresh("Import cancelled");
        return cancel_collection();
    }
    if (!scan.error.empty()) {
        panel.set_preview({});
        return panel.refresh(scan.error);
    }
    if (!scan.accepting) {
        panel.scanned(!scan.folders.empty());
        return review_collection(std::move(scan.selection));
    }
    if (scan.selection.changed) {
        panel.preview.changed += scan.selection.changed;
        for (auto &issue : scan.selection.problems) panel.preview.problems.push_back(std::move(issue));
        auto revised = panel.preview;
        revised.files.erase(std::remove_if(revised.files.begin(), revised.files.end(),
            [&](const auto &file) { return scan.stale.count(file.path); }), revised.files.end());
        return review_collection(std::move(revised));
    }
    if (!panel.preview.manifest.empty()) {
        auto attempted = retrying_import_ ? std::move(retry_import_.attempted) : std::map<std::string, std::string>{};
        for (auto it = attempted.begin(); it != attempted.end();) {
            if (std::none_of(tabs_.begin(), tabs_.end(), [&](auto &tab) { return tab->document_->path == it->second; }))
                it = attempted.erase(it);
            else ++it;
        }
        for (auto &file : scan.selection.files)
            attempted[panel.preview.record_name(file.path)] = file.path;
        retry_import_ = {*panel.source, import_stream_, panel.plan.folder, panel.plan.parent, std::move(attempted)};
        panel.can_retry = true;
    }
    hide_collection();
    panel.plan = {};
    for (auto &problem : scan.selection.problems) failed_opens_.push_back(std::move(problem));
    bool reuse = scan.selection.positions.empty();
    open_selected(scan.selection.files, {}, std::move(scan.selection.positions), scan.selection.project, reuse);
}

void EditorTabs::review_collection(FileList selection) {
    // Startup lists can arrive before LoadPreferences creates the first tab.
    if (!window_.editor) {
        pending_collection_ = std::move(selection);
        return;
    }
    if (!collecting() && (selection.matches || !selection.manifest.empty())) {
        add_child(collection_);
        collection_->set_visible(true);
        collection_->source = FileList::File{selection.origin, {}, {}};
        import_stream_ = std::move(selection.manifest);
        if (selection.project) {
            collection_->plan.folder = selection.project->path();
            collection_->plan.parent = selection.project->version();
        }
        arrange(bounds());
        collection_->focus_list();
        if (!selection.matches) return scan_import(false);
    }
    if (collecting() && collection_->source) {
        if (selection.matches) collection_->plan.folder.clear();
        collection_->set_preview(std::move(selection), true);
        const auto &files = collection_->preview.files;
        for (size_t i = 0; i < files.size(); ++i) {
            auto prior = retry_import_.attempted.find(collection_->preview.record_name(files[i].path));
            for (const auto &tab : tabs_) {
                if (!SzpontDesktop::DocumentLaunch::same_object(files[i].version, tab->document_->version)) {
                    if (!retrying_import_ || prior == retry_import_.attempted.end() || prior->second != tab->document_->path) continue;
                    collection_->notes[i] = msg_id("Open at previous location · ");
                    collection_->skip_live(i);
                    break;
                }
                collection_->notes[i] = msg_id(tab->dirty() ? "Local edits · " : "Already open · ");
                collection_->skip_live(i);
                break;
            }
        }
        collection_->focus_list();
        return collection_->refresh();
    }
    auto &panel = *window_.editor->recents_;
    panel.collection = std::move(selection);
    panel.show_rows(std::move(panel.collection->problems), true);
    auto count = panel.collection->files.size();
    panel.open->set_text(msg_id("Open valid (") + std::to_string(count) + ")");
    panel.open->set_visible(count != 0);
}

void EditorTabs::open_comparison(const FilePicker::OpenFile &target, const FilePicker::OpenFile &source) {
    auto job = std::make_unique<FileJob>(Operation::Open, 0, 0);
    job->picked = target;
    job->compare_source = source;
    queued_opens_.push_back({std::move(job), {}});
    dispatch();
}

void EditorTabs::open_selected(const std::vector<FilePicker::OpenFile> &files, Position position,
                               std::vector<std::vector<Position>> positions, FileList::Project project, bool reuse) {
    for (size_t i = 0; i < files.size(); ++i) {
        auto job = std::make_unique<FileJob>(Operation::Open, 0, 0);
        job->picked = files[i];
        if (!positions.empty()) position = positions[i].front();
        job->interpretation = position.encoding;
        job->verified_position = position.encoding.has_value();
        job->start_line = position.line;
        job->start_column = position.column;
        queued_opens_.push_back({std::move(job), {}, reuse, project});
        if (!positions.empty()) queued_opens_.back().positions = std::move(positions[i]);
    }
    dispatch();
}

void EditorTabs::reopen_last(unsigned long id) {
    if (blocked()) return;
    if (history_blocked()) return review_profile();
    // Serialize lookup behind this window's pending closes and removals.
    auto job = std::make_unique<FileJob>(Operation::ListRecent, 0, 0);
    job->closed_mode = true;
    job->closed_id = id;
    submit_profile(std::move(job));
}

void EditorTabs::accept_reopen(std::unique_ptr<FileJob> job) {
    if (job->error.empty() && job->document.inspect().change != DiskChange::Unchanged)
        job->error = "File or folder changed while reopening.";
    if (!job->error.empty())
        return window_.editor->status(msg_id("Cannot reopen: ") + job->path + " — " + message_part(job->error), true);

    // A live buffer, including an unsaved one, always owns its view and edits.
    for (size_t i = 0; i < tabs_.size(); ++i) {
        const auto &doc = *tabs_[i]->document_;
        const bool same = doc.same_identity(job->document);
        if (doc.path != job->path && !same) continue;
        activate(i);
        if (!same || job->confirm)
            window_.editor->status("Disk version changed. Existing tab kept.", true);
        return;
    }
    if (tabs_.size() >= session_limit && !placeholder_) return window_.editor->status("Tab limit reached. Closed tab kept.", true);
    if (!job->confirm) return accept(std::move(job));

    auto pending = std::shared_ptr<FileJob>(std::move(job));
    window_.editor->dialog_->present("File or folder changed or replaced",
        pending->path + msg_id("\nOpen the current disk version from the start?"), "Open", [this, pending]() {
            auto next = std::make_unique<FileJob>(Operation::Open, 0, 0);
            next->path = pending->path;
            next->reviewed = std::make_unique<Document>(std::move(pending->document));
            next->reopen = std::move(pending->reopen);
            next->requested_at = pending->requested_at;
            queued_opens_.push_front({std::move(next), {}});
            dispatch();
        });
}

const SessionTab *EditorTabs::recent_view(const RecentEntry &item) const {
    for (const auto &view : archived_marks_) if (item.matches_view(view)) return &view;
    for (const auto &[index, view] : skipped_views_) if (item.matches_view(view)) return &view;
    return nullptr;
}

void EditorTabs::open_recent(FileJob &checked) {
    auto job = std::make_unique<FileJob>(Operation::Open, 0, 0);
    const auto &doc = checked.document;
    job->picked = FilePicker::OpenFile{doc.path, doc.version, doc.parent};
    job->recent_source = std::move(checked.entry);
    job->requested_at = checked.requested_at;
    job->inspection = checked.inspection;
    job->skip_position = checked.confirm;
    job->reviewed = std::make_unique<Document>(std::move(checked.document));
    queued_opens_.push_back({std::move(job), {}});
    dispatch();
}

void EditorTabs::open(const std::string &path, Position position) {
    auto job = std::make_unique<FileJob>(Operation::Open, 0, 0);
    job->path = path;
    if (path.empty()) job->error = "No file selected.";
    else if (path.front() != '/') {
        char cwd[4096];
        if (!getcwd(cwd, sizeof(cwd))) job->error = "Current folder unavailable:";
        else job->path = std::string(cwd) + "/" + path;
    }
    if (!job->error.empty()) {
        arrivals_.push_back(std::move(job));
        return dispatch();
    }
    job->start_line = position.line;
    job->start_column = position.column;
    job->store = std::make_shared<RecoveryStore>();
    io_.submit(std::move(job));
}

void EditorTabs::scan() {
    auto job = std::make_unique<FileJob>(Operation::Claim, 0, 0);
    job->store = std::make_shared<RecoveryStore>();
    io_.submit(std::move(job));
}

void EditorTabs::archive_marks(SessionTab view) {
    auto old = std::find_if(skipped_views_.begin(), skipped_views_.end(),
                            [&](const auto &saved) { return saved.second.path == view.path; });
    if (old != skipped_views_.end()) {
        if (explicit_files_) {
            view.active = old->second.active;
            old->second = std::move(view);
            return;
        }
        skipped_views_.erase(old);
    }
    if (view.bookmarks.empty()) return;
    view.active = false;
    view.bookmarks_only = true;
    archived_marks_.push_back(std::move(view));
    if (archived_marks_.size() > 64) archived_marks_.pop_front();
}

void EditorTabs::restore_marks(Editor &editor, const RecentEntry *source, const SessionTab *closed) {
    const auto &doc = *editor.document_;
    if (source && source->path != doc.path) {
        // Rebind only the session snapshot for the approved disk image.
        auto move_view = [&](SessionTab &view) {
            if (!source->matches_view(view)) return;
            view.path = doc.path;
            view.base = SessionBase::capture(doc);
        };
        for (auto &view : archived_marks_) move_view(view);
        for (auto &[index, view] : skipped_views_) move_view(view);
    }
    auto restore = [&](const SessionTab &view) {
        editor.bookmarks_.restore(view, doc, editor.buffer_.text);
        if (!editor.bookmarks_.positions().empty()) marks_active_ = editor.marks_managed_ = true;
    };
    auto it = std::find_if(archived_marks_.begin(), archived_marks_.end(),
                           [&](const auto &view) { return view.path == doc.path; });
    if (closed || it != archived_marks_.end()) {
        restore(closed ? *closed : *it);
        if (it != archived_marks_.end() && (!explicit_files_ || editor.marks_managed_)) archived_marks_.erase(it);
        return;
    }
    for (const auto &[index, view] : skipped_views_) {
        if (view.path == doc.path) {
            restore(view);
            return;
        }
    }
}

void EditorTabs::checkpoint(unsigned long selected) {
    if (!tracking_ || restoring_ || committing_ || clearing_ || repairing()) return;
    if (explicit_files_ && !marks_active_) return;
    auto job = session_snapshot(selected);
    // An untouched startup placeholder may mean the volume is offline.
    if (placeholder_ && !tabs_.empty() && job->layout.empty()) return;
    submit_profile(std::move(job));
}

std::unique_ptr<FileJob> EditorTabs::session_snapshot(unsigned long selected) {
    if (!selected && window_.editor) selected = window_.editor->id_;
    auto job = std::make_unique<FileJob>(Operation::SaveSession, 0, 0);
    job->session = session_;
    for (auto &tab : tabs_) {
        const auto &path = tab->document_->path;
        if (explicit_files_ && !tab->marks_managed_) continue;
        if (path.empty() || tab->document_->sync_pending) continue;
        auto &text = *tab->text_;
        job->layout.push_back({path, tab->global_line(), tab->global_column(), tab->id_ == selected,
                               text.word_wrap(), text.line_numbers(), {}, tab->document_});
        if (!tab->dirty() && !tab->document_->preview) job->layout.back().selection = text.view_state();
        if (!tab->dirty()) tab->bookmarks_.save(job->layout.back(), tab->buffer_.text);
        if (explicit_files_) {
            // A file-manager launch must not add tabs to the normal startup layout.
            auto &view = job->layout.back();
            auto old = std::find_if(skipped_views_.begin(), skipped_views_.end(),
                                    [&](const auto &saved) { return saved.second.path == path; });
            view.bookmarks_only = old == skipped_views_.end();
            view.active = !view.bookmarks_only && old->second.active;
            if (view.bookmarks_only && view.bookmarks.empty()) job->layout.pop_back();
        }
    }
    // Keep offline and declined views in their original slots until a
    // successful open supersedes them or the workspace is explicitly cleared.
    for (const auto &[index, view] : skipped_views_) {
        if (std::any_of(job->layout.begin(), job->layout.end(), [&](const auto &item) {
            return item.path == view.path;
        })) continue;
        auto copy = view;
        // The fallback editor shown while a volume is offline isn't the
        // session's active tab. Keep that designation on its unresolved slot.
        if (copy.active) for (auto &item : job->layout) item.active = false;
        job->layout.insert(job->layout.begin() + std::min(index, job->layout.size()), std::move(copy));
    }
    for (const auto &saved : archived_marks_) {
        if (job->layout.size() >= session_limit) break;
        if (std::none_of(job->layout.begin(), job->layout.end(), [&](const auto &view) { return view.path == saved.path; }))
            job->layout.push_back(saved);
    }
    return job;
}

void EditorTabs::restore(bool startup, bool explicit_files) {
    if (restoring_ || clearing_ || committing_) return;
    if (!session_queue_.jobs.empty() && !session_queue_.jobs.front()->error.empty()) return review_profile();
    restoring_ = true;
    startup_ = startup;
    explicit_files_ = explicit_files;
    restored_active_ = 0;
    auto job = std::make_unique<FileJob>(Operation::LoadSession, 0, 0);
    job->session = session_;
    submit_profile(std::move(job));
}

void EditorTabs::clear_session() {
    if (restoring_ || clearing_ || committing_) return;
    clearing_ = true;
    tracking_ = false;
    skipped_views_.clear();
    archived_marks_.clear();
    auto job = std::make_unique<FileJob>(Operation::ClearSession, 0, 0);
    job->session = session_;
    submit_profile(std::move(job));
}

void EditorTabs::loaded(FileJob &job) {
    tracking_ = job.error.empty();
    if (!tracking_) window_.editor->status(job.error, true);
    else {
        skipped_views_.clear();
        archived_marks_.clear();
        layout_.clear();
        for (auto &view : job.layout) {
            if (view.bookmarks_only) archive_marks(std::move(view));
            else if (explicit_files_) skipped_views_.emplace_back(skipped_views_.size(), std::move(view));
            else layout_.push_back(std::move(view));
        }
        if (explicit_files_) {
            restoring_ = false;
            return;
        }
        if (layout_.empty() && !startup_) window_.editor->status("No saved tabs. Remembering this window.");
    }
    next_view_ = 0;
    advance_restore();
}

void EditorTabs::repair_closed(const std::vector<ClosedTab> &tabs, int selected, unsigned long observed) {
    if (blocked() || restoring_ || clearing_ || batch_ != Batch::Idle || size_t(selected) >= tabs.size()) return;
    if (history_blocked()) return review_profile();
    repair_->closed = true;
    repair_->observed_at = observed;
    for (const auto &tab : tabs) {
        Relocation item{};
        item.slot = tab.id;
        item.original = tab.view;
        repair_->items.push_back(std::move(item));
    }
    const auto &path = tabs[selected].view.path;
    auto end = path.rfind('/');
    show_repair(path.substr(0, end ? end : 1), false);
    repair_->list->set_selected(selected);
}

void EditorTabs::repair_paths() {
    if (blocked() || restoring_ || clearing_ || batch_ != Batch::Idle) return;
    if (explicit_files_) return window_.editor->status("Restore the saved session before repairing paths.");
    if (!tracking_ || skipped_views_.empty()) return window_.editor->status("No skipped session documents.");
    std::string common;
    for (const auto &[slot, view] : skipped_views_) {
        if (common.empty()) common = view.path.substr(0, view.path.rfind('/') + 1);
        while (common.size() > 1 && view.path.compare(0, common.size(), common))
            common.resize(common.rfind('/', common.size() - 2) + 1);
        Relocation item{};
        item.slot = slot;
        item.original = view;
        repair_->items.push_back(std::move(item));
    }
    if (common.size() > 1) common.pop_back();
    show_repair(common, false);
}

void EditorTabs::locate_folder(Editor &editor) {
    if (blocked() || restoring_ || clearing_ || batch_ != Batch::Idle || editor.saving_) return;
    const auto &from = editor.lost_folder_.empty() ? editor.parent_ : editor.lost_folder_;
    repair_->items = folder_tabs(from);
    if (repair_->items.empty()) return;
    show_repair(from, true);
}

void EditorTabs::show_repair(const std::string &from, bool live) {
    repair_->live = live;
    repair_->use_folder->set_text(repair_->closed ? "Pick file…" : "Use row folder");
    repair_->browse->set_text(repair_->closed ? "Pick folder…" : "Browse…");
    repair_->publishing(false);
    repair_->from->set_text(from);
    repair_->picked = {};
    repair_->to->set_text("");
    repair_->invalidate_preview();
    add_child(repair_);
    repair_->set_visible(true);
    arrange(bounds());
    window_.set_focus_scope(repair_.get());
    repair_->to->set_focus();
}

void EditorTabs::finish_repair(bool apply) {
    if (!repairing() || repair_->saving) return;
    if (apply) {
        if (repair_->closed) {
            if (history_queue_.active || !history_queue_.jobs.empty()) {
                repair_->message = "History write pending. Retry or choose Later and review with F10.";
                return repair_->update();
            }
            auto job = std::make_unique<FileJob>(Operation::RepairClosed, repair_->serial, 0);
            job->requested_at = repair_->observed_at;
            for (const auto &item : repair_->items) {
                if (!item.selected || !item.preview) continue;
                for (const auto &prior : job->relocations) {
                    if (item.preview->same_object(*prior.preview)) {
                        repair_->message = "Select only one closed tab for each file.";
                        return repair_->update();
                    }
                }
                job->relocations.push_back(item);
            }
            if (job->relocations.empty()) return;
            repair_->publishing(true);
            return submit_profile(std::move(job));
        }
        if (repair_->live) {
            auto job = std::make_unique<FileJob>(Operation::FollowRename, repair_->serial, 0);
            job->confirm = true;
            job->path = repair_->from->text();
            job->new_folder = repair_->to->text();
            job->destination_parent = repair_->picked;
            for (const auto &item : repair_->items)
                if (item.selected && item.preview) job->relocations.push_back(item);
            if (job->relocations.empty()) return;
            repair_->publishing(true);
            return io_.submit(std::move(job));
        }
        if (!tracking_ || session_queue_.active || !session_queue_.jobs.empty()) {
            repair_->message = "Session write pending. Try again or choose Later and review with F10.";
            repair_->update();
            return;
        }
        auto job = session_snapshot(0);
        job->op = Operation::CommitRelocation;
        for (const auto &item : repair_->items)
            if (item.selected && item.preview) job->relocations.push_back(item);
        if (job->relocations.empty()) return;
        restoring_ = true;
        repair_->publishing(true);
        io_.submit(std::move(job));
        return;
    }
    repair_->items.clear();
    repair_->closed = false;
    repair_->live = false;
    window_.set_focus_scope(nullptr);
    repair_->set_visible(false);
    remove_child(repair_);
    window_.editor->focus_editor();
    update();
    if (!approved_moves_.empty()) {
        relocating_ = restoring_ = true;
        restored_active_ = placeholder_ ? 0 : window_.editor->id_;
        advance_restore();
    } else if (std::exchange(startup_, false)) scan();
    else offered_.clear();
    dispatch();
}

void EditorTabs::advance_restore() {
    if (!approved_moves_.empty()) {
        auto job = std::make_unique<FileJob>(Operation::Open, 0, 0);
        job->relocations.push_back(std::move(approved_moves_.front()));
        approved_moves_.pop_front();
        const auto &item = job->relocations.front();
        job->view = item.original.relocated(item.path, *item.preview, item.moved);
        job->path = item.path;
        job->store = std::make_shared<RecoveryStore>();
        io_.submit(std::move(job));
        return;
    }
    // Never queue a window's worth of decoded buffers behind a recovery prompt.
    while (next_view_ < layout_.size()) {
        auto &view = layout_[next_view_++];
        if (std::find(batch_paths_.begin(), batch_paths_.end(), view.path) != batch_paths_.end()) {
            auto live = std::find_if(tabs_.begin(), tabs_.end(), [&](const auto &tab) {
                return tab->document_->path == view.path;
            });
            if (live != tabs_.end()) {
                if (view.active) restored_active_ = (*live)->id_;
                continue;
            }
        }
        skipped_views_.emplace_back(next_view_ - 1, view);
        auto job = std::make_unique<FileJob>(Operation::Open, 0, 0);
        job->view = std::move(view);
        job->path = job->view->path;
        job->store = std::make_shared<RecoveryStore>();
        io_.submit(std::move(job));
        return;
    }
    layout_.clear();
    batch_paths_.clear();
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i]->id_ == restored_active_) { activate(i); break; }
    }
    restoring_ = false;
    relocating_ = false;
    if (!placeholder_) checkpoint();
    if (!session_queue_.jobs.empty() && !session_queue_.jobs.front()->error.empty())
        window_.editor->status(message_part(session_queue_.jobs.front()->error) + msg_id(" F10: retry."), true);
    if (std::exchange(missing_views_, false)) {
        repair_paths();
        if (repairing()) return;
    }
    if (std::exchange(startup_, false)) scan();
    else offered_.clear();
}

void EditorTabs::save_controls() {
    export_tabs_->set_visible(batch_ == Batch::Idle);
    clipboard_button_->set_visible(batch_ == Batch::Idle);
    skip_->set_visible(batch_ == Batch::Paused);
    rescue_->set_visible(batch_ == Batch::Paused && plan_);
    stop_->set_visible(batch_ != Batch::Idle && !stopping_);
    save_all_->set_text(batch_ == Batch::Idle ? "Save All (Ctrl+Alt+S)" : stopping_ ? "Stopping…" :
                        batch_ == Batch::Manifest ? "Retry queue" :
                        batch_ == Batch::Preparing ? "Preparing…" : batch_ == Batch::Paused ? "Resume" : "Saving…");
    arrange(bounds());
    update();
}

void EditorTabs::retry_manifest() {
    if (batch_ != Batch::Manifest || blocked() || !plan_) return;
    for (auto &tab : tabs_) if (tab->manifest_issue_) tab->clear_space();
    batch_ = Batch::Preparing;
    save_controls();
    batch_job(Operation::RetryManifest);
}

void EditorTabs::save_all() {
    if (batch_ == Batch::Manifest) return retry_manifest();
    if (batch_ == Batch::Paused) return resume_saves(false);
    if (batch_ != Batch::Idle || blocked()) return;
    for (auto &tab : tabs_) {
        if (!tab->dirty()) {
            // Save All can beat the directory watch notification.
            const auto &doc = *tab->document_;
            file_version_t leaf{};
            if (doc.path.empty() || doc.preview || !szpont_lversion(doc.path.c_str(), &leaf) ||
                errno != ENOENT || !doc.can_recreate(doc.inspect())) continue;
            tab->kept_local_ = true;
            tab->title();
        }
        saves_.push_back({tab->id_, tab->generation_, tab->revision_, tab->document_});
    }
    if (saves_.empty()) return window_.editor->status("All documents are up to date.");
    start_saves();
}

void EditorTabs::start_saves() {
    save_results_ = {};
    original_ = window_.editor->id_;
    waiting_.swap(saves_);
    for (const auto &item : waiting_) participants_.push_back(item.owner);
    batch_ = Batch::Ready;
    propose_saves(true);
}

Editor *EditorTabs::save_source(const SaveItem &item) const {
    auto *tab = source(item.owner);
    if (!tab || tab->saving_ || tab->generation_ != item.generation || tab->revision_ != item.revision ||
        tab->document_ != item.base.lock()) return nullptr;
    return tab;
}

void EditorTabs::propose_saves(bool first) {
    auto &rows = selection_->rows;
    rows.clear();
    SaveBatch::Allowance space;
    for (auto it = waiting_.begin(); it != waiting_.end();) {
        auto *tab = save_source(*it);
        if (!tab) {
            ++save_results_.skipped;
            it = waiting_.erase(it);
            continue;
        }
        auto cost = SaveBatch::recovery_cost(*tab->document_, tab->buffer_);
        auto label = tab->document_->path.empty() ? msg_id("Untitled #") + std::to_string(it->owner) : display_path(tab->document_->path);
        rows.push_back({"r" + std::to_string(it->revision) + " · " + label, cost, space.take(cost)});
        ++it;
    }
    if (waiting_.empty()) return finish_saves();
    if (first && space.count == rows.size()) return select_saves(false);
    // Deferred tabs keep their rolling recovery timers, but must not be
    // published to their originals by idle autosave after an explicit Stop.
    for (const auto &item : waiting_) if (auto *tab = source(item.owner)) {
        tab->cancel_autosave();
        tab->autosave_paused_ = true;
    }
    selection_->results = save_results_;
    add_child(selection_);
    selection_->set_visible(true);
    save_controls();
    window_.set_focus_scope(selection_.get());
    selection_->propose();
}

void EditorTabs::select_saves(bool stop) {
    auto &rows = selection_->rows;
    if (selection_->is_visible()) {
        window_.set_focus_scope(nullptr);
        selection_->set_visible(false);
        remove_child(selection_);
        window_.editor->focus_editor();
    }
    if (stop) {
        stopping_ = true;
        return finish_saves();
    }
    // Validate the complete selection again before the first buffer copy.
    SaveBatch::Allowance space;
    bool individual = false;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (!rows[i].included) continue;
        auto *tab = save_source(waiting_[i]);
        if (!tab || rows[i].cost != SaveBatch::recovery_cost(*tab->document_, tab->buffer_))
            return propose_saves(false);
        if (rows[i].cost > SaveBatch::budget && !space.count && !individual) individual = true;
        else if (individual || !space.take(rows[i].cost)) return propose_saves(false);
    }
    if (!individual && !space.count) return propose_saves(false);
    auto it = waiting_.begin();
    for (const auto &row : rows) {
        if (!row.included) { ++it; continue; }
        saves_.push_back(*it);
        it = waiting_.erase(it);
    }
    rows.clear();
    if (individual) {
        // No batch lease or image. Use the normal save job and conflict
        // dialogs, tracking its completion through the same queue token.
        save_controls();
        return advance_saves();
    }
    auto plan = std::make_shared<SaveBatch>();
    for (auto &item : saves_) {
        auto *tab = source(item.owner);
        item.index = plan->entries.size();
        auto &entry = plan->entries.emplace_back();
        entry.cost = SaveBatch::recovery_cost(*tab->document_, tab->buffer_);
        entry.store = tab->recovery_;
        entry.base = tab->document_;
        entry.record.revision = tab->revision_;
        entry.draft = std::make_unique<Recovery>();
        entry.draft->buffer = tab->buffer_;
        tab->recovery_published_ = true;
    }
    plan_ = std::move(plan);
    batch_ = Batch::Preparing;
    save_controls();
    batch_job(Operation::PrepareBatch);
}

void EditorTabs::batch_job(Operation op, size_t index) {
    auto job = std::make_unique<FileJob>(op, 0, 0);
    job->batch = plan_;
    job->batch_index = index;
    io_.submit(std::move(job));
}

void EditorTabs::show_batch(std::shared_ptr<SaveBatch> plan, bool live) {
    // A cancelled or skipped revision must not be published by an idle
    // timer as soon as the review releases the window.
    if (live) for (const auto &item : saves_) {
        auto *tab = source(item.owner);
        if (!tab || item.base.lock() != tab->document_) continue;
        tab->cancel_autosave();
        tab->autosave_paused_ = true;
    }
    batch_review_->live = live;
    batch_review_->rescuing = batch_review_->attempted = false;
    batch_review_->plan = std::move(plan);
    add_child(batch_review_);
    batch_review_->set_visible(true);
    arrange(bounds());
    window_.set_focus_scope(batch_review_.get());
    batch_review_->refresh(live && batch_ != Batch::Paused);
    if (!live && batch_review_->plan->portable) {
        batch_review_->rescuing = true;
        for (auto &e : batch_review_->plan->entries) e.included = bool(e.draft);
        batch_review_->check.emit(Operation::CheckRescue, true, {}, 0);
    }
}

void EditorTabs::cancel_batch(bool compare) {
    if (!reviewing_batch() || batch_review_->picking()) return;
    if (batch_review_->rescuing && !batch_review_->attempted && batch_ != Batch::Paused && !batch_review_->plan->portable) {
        batch_review_->rescuing = false;
        return batch_review_->refresh();
    }
    if (batch_review_->attempted && !batch_review_->live) {
        for (auto &e : batch_review_->plan->entries)
            e.choice = e.record.saved && e.draft ? SaveBatch::Choice::Keep : SaveBatch::Choice::Skip;
        batch_review_->rescuing = false;
        return apply_batch();
    }
    int selected = batch_review_->selected();
    unsigned long owner = 0;
    if (compare) {
        for (const auto &item : saves_) if (item.index == size_t(selected)) owner = item.owner;
        if (!owner) return;
    }
    window_.set_focus_scope(nullptr);
    batch_review_->set_visible(false);
    remove_child(batch_review_);
    if (batch_ == Batch::Paused && !batch_review_->attempted) {
        batch_review_->plan.reset();
        window_.editor->focus_editor();
        return;
    }
    if (!batch_review_->live) {
        for (auto &entry : batch_review_->plan->entries) if (entry.store) offered_.push_back(entry.store);
        batch_review_->plan.reset();
        window_.editor->focus_editor();
        window_.editor->status(rescue_picker_ && batch_review_->rescuing ? "Rescue kept. Ctrl+Alt+R to reopen." :
                               "Interrupted save kept for the next launch.");
        return retry_dispatch();
    }
    if (batch_review_->attempted) {
        for (auto it = saves_.begin(); it != saves_.end();) {
            auto &record = plan_->entries[it->index].record;
            if (record.saved || record.skipped) {
                if (record.saved) save_results_.published(record.copy);
                else ++save_results_.skipped;
                it = saves_.erase(it);
            } else ++it;
        }
    }
    batch_review_->plan.reset();
    stopping_ = !saves_.empty();
    finish_saves();
    window_.editor->focus_editor();
    if (compare) for (size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i]->id_ != owner) continue;
        activate(i);
        if (tabs_[i]->document_->path.empty()) return tabs_[i]->status("Untitled document has no disk version.");
        return tabs_[i]->compare();
    }
}

void EditorTabs::apply_batch() {
    if (batch_review_->picking()) return;
    if (batch_review_->rescuing) {
        if (batch_review_->plan->rescue_folder.empty()) return batch_review_->pick_folder();
        return batch_review_->check.emit(batch_review_->plan->ready_to_copy ? Operation::PublishRescue : Operation::CheckRescue,
                                         false, {}, 0);
    }
    if (batch_ == Batch::Paused) return cancel_batch(false);
    window_.set_focus_scope(nullptr);
    batch_review_->set_visible(false);
    remove_child(batch_review_);
    plan_ = std::move(batch_review_->plan);
    if (batch_review_->live) {
        batch_ = Batch::Preparing;
        window_.editor->focus_editor();
        save_controls();
        return batch_job(plan_->rescue_only ? Operation::PrepareBatch : Operation::SelectBatch);
    }
    save_results_ = {};
    original_ = window_.editor->id_;
    batch_ = Batch::Preparing;
    for (size_t i = 0; i < plan_->entries.size(); ++i) {
        auto &entry = plan_->entries[i];
        if (!entry.draft || entry.choice == SaveBatch::Choice::Skip || tabs_.size() >= session_limit) {
            if (entry.store) offered_.push_back(entry.store);
            if (entry.draft) {
                entry.choice = SaveBatch::Choice::Skip;
                ++save_results_.skipped;
            }
            continue;
        }
        auto &tab = destination();
        ++tab.generation_;
        tab.install(std::move(entry.draft->document), &entry.draft->buffer, entry.store);
        tab.conflict_ = entry.draft->review;
        tab.revision_ = std::max(tab.revision_, entry.record.revision);
        if (startup_ && !tab.document_->path.empty()) batch_paths_.push_back(tab.document_->path);
        tab.autosave_paused_ = true;
        entry.base = tab.document_;
        entry.draft->buffer = tab.buffer_;
        if (entry.choice == SaveBatch::Choice::Review || entry.choice == SaveBatch::Choice::Keep) {
            if (entry.choice == SaveBatch::Choice::Review && entry.state == SaveBatch::State::Changed &&
                !tab.document_->path.empty() && !tab.document_->unresolved)
                batch_conflicts_.push_back(tab.id_);
            tab.status(tab.document_->path.empty() ? "Recovered copy. Save as a new file." : "Recovered draft. F7: compare, or save a copy.", true);
            continue;
        }
        participants_.push_back(tab.id_);
        saves_.push_back({tab.id_, tab.generation_, tab.revision_, tab.document_, 0, false, i,
                          entry.choice == SaveBatch::Choice::Copy});
    }
    window_.editor->focus_editor();
    save_controls();
    if (batch_review_->attempted) {
        for (auto &entry : plan_->entries) if (entry.record.saved && entry.record.copy) ++save_results_.copies;
        batch_ = Batch::Ready;
        return finish_saves();
    }
    batch_job(Operation::SelectBatch);
    retry_dispatch();
}

bool EditorTabs::resume_space(FileJob &job) {
    if (batch_ != Batch::Paused || stopping_ || saves_.empty() || blocked()) return false;
    auto &item = saves_.front();
    if (item.owner != job.owner || item.revision != job.revision || item.index != job.batch_index) return false;
    if (job.copy && job.selection) {
        item.copy = true;
        if (plan_) plan_->entries.at(item.index).selection = job.selection;
    }
    item = {job.owner, job.generation, job.revision, job.base, 0, false, item.index, item.copy};
    batch_ = Batch::Running;
    save_controls();
    return bind_save(job);
}

bool EditorTabs::bind_save(FileJob &job) {
    if (batch_ != Batch::Running) return false;
    auto &item = saves_.front();
    auto *tab = source(item.owner);
    if (!tab || item.request || item.owner != job.owner || item.revision != job.revision || item.base.lock() != job.base)
        return false;
    // Save As advances the generation twice (picker, then submission).
    // Replacement confirmation resubmits this same generation and target.
    item.request = job.generation;
    job.batch = plan_;
    job.batch_index = item.index;
    if (plan_ && !job.copy && !job.resuming && !job.target) {
        const auto &entry = plan_->entries.at(item.index);
        if (entry.choice == SaveBatch::Choice::Split) {
            tab->guard_picker_save(job, entry.output_bytes);
            if (!job.base->unresolved) {
                job.split_link = true;
                job.reviewed = std::make_unique<Document>(*job.base);
            }
        }
    }
    return true;
}

void EditorTabs::autosave_result(const FileJob &job, const std::shared_ptr<const Document> &successor) {
    // Save All may have captured a newer edit while this write was running.
    // Carry only the verified baseline forward, never the queued revision.
    for (auto &item : saves_) {
        if (item.owner != job.owner || item.request || item.generation != job.generation ||
            item.base.lock() != job.base) continue;
        if (successor) item.base = successor;
        else item.needs_review = true;
        break;
    }
}

void EditorTabs::save_result(const FileJob &job) {
    if (batch_ != Batch::Running) return;
    const auto &item = saves_.front();
    if (item.owner != job.owner || item.request != job.generation || item.revision != job.revision ||
        item.base.lock() != job.base) return;
    // Dispatch only after Editor::saved has installed the new baseline or
    // displayed the failure. SyncPending still needs an explicit retry.
    if (job.result != StoreResult::Saved) {
        if (plan_ && job.result == StoreResult::Conflict) {
            auto &entry = plan_->entries.at(item.index);
            if (entry.choice == SaveBatch::Choice::Split) {
                entry.choice = SaveBatch::Choice::Resume;
                entry.can_split = false;
            }
        }
        // A failed picker token must not trap Resume in a conflict loop.
        // Keep it for ENOSPC retries, which revalidate the original snapshot.
        if (plan_ && job.selection && job.result == StoreResult::Conflict && !job.issue.recoverable())
            plan_->entries.at(item.index).selection.reset();
        batch_ = Batch::Attention;
        return;
    }
    save_results_.published(job.rescue);
    if (plan_ && plan_->needs_review) {
        for (auto &pending : saves_) {
            auto &entry = plan_->entries.at(pending.index);
            if (!entry.recheck || !entry.base) continue;
            auto *tab = source(pending.owner);
            if (!tab || pending.base.lock() != tab->document_ || pending.revision != tab->revision_ ||
                pending.generation != tab->generation_) {
                entry.choice = SaveBatch::Choice::Skip;
                entry.can_split = false;
                continue;
            }
            // Only the inspected metadata changed. Keep the widget, undo
            // history and revision, and invalidate old disk observations.
            tab->document_ = entry.base;
            pending.base = entry.base;
            tab->monitor_document();
        }
    }
    if (!job.batch_error.empty()) {
        progress_error_ = job.batch_error;
        if (!job.issue.recoverable()) stopping_ = true;
    }
    saves_.pop_front();
    batch_ = !progress_error_.empty() && !stopping_ ? Batch::Manifest : Batch::Ready;
    if (batch_ == Batch::Manifest) {
        window_.editor->show_manifest(job.issue);
        save_controls();
    }
}

void EditorTabs::closing_tab(unsigned long owner) {
    // Other tabs can close independently. A queued ID which disappears is
    // skipped; a close prompt which is cancelled invalidates its generation.
    if (batch_ == Batch::Running && saves_.front().owner == owner) stop_saves(true);
}

void EditorTabs::stop_saves(bool closing) {
    if (batch_ == Batch::Idle) return;
    if (!closing && blocked()) return;
    // Never cancel a publication halfway through. A close negotiation takes
    // over the normal per-editor continuation, including its revision check.
    stopping_ = true;
    if (!closing && (batch_ == Batch::Running || batch_ == Batch::Preparing || batch_ == Batch::Ending)) {
        save_controls();
        return;
    }
    finish_saves(closing);
}

void EditorTabs::finish_saves(bool closing) {
    for (auto &tab : tabs_) if (tab->manifest_issue_) tab->clear_space();
    if (!closing && !stopping_ && saves_.empty() && !waiting_.empty() && progress_error_.empty()) {
        if (!plan_) return propose_saves(false);
        // Wait for queued skips and the retirement barrier before offering a
        // new batch. A failed or uncertain manifest still owns the journal.
        batch_ = Batch::Ending;
        save_controls();
        return batch_job(Operation::EndBatch);
    }
    if (plan_) {
        if (batch_ != Batch::Ending && progress_error_.empty() && (batch_ != Batch::Preparing || !closing)) batch_job(Operation::EndBatch);
        plan_.reset();
    }
    // Recheck even completed items: a user can edit an earlier document
    // while a later one waits for a path or conflict resolution.
    size_t unsaved = 0, target = active_;
    for (auto owner : participants_) {
        auto found = std::find_if(tabs_.begin(), tabs_.end(), [owner](auto &tab) { return tab->id_ == owner; });
        if (found == tabs_.end()) continue;
        auto &tab = **found;
        if (tab.space_after_.action == Editor::Transition::Batch) tab.clear_space();
        if (tab.measuring_ && tab.measuring_->after == Editor::Transition::Batch) tab.measuring_.reset();
        if (closing && tab.pending_.action == Editor::Transition::Batch) tab.pending_ = {};
        if (tab.dirty()) {
            if (!unsaved) target = found - tabs_.begin();
            ++unsaved;
        }
    }
    if (!closing && !unsaved) {
        for (size_t i = 0; i < tabs_.size(); ++i)
            if (tabs_[i]->id_ == original_) target = i;
    }
    if (!closing && target != active_) activate(target, false);
    auto summary = std::string(stopping_ ? msg_id("Stopped: ") : collection_saves_ ? msg_id("Save selected: ") : msg_id("Save All: ")) + save_results_.summary();
    if (unsaved) summary += ", " + std::to_string(unsaved) + msg_id(" still unsaved");
    auto pending = saves_.size() + waiting_.size();
    if (pending) summary += ", " + std::to_string(pending) + msg_id(" pending");
    if (!progress_error_.empty()) summary = message_part(std::exchange(progress_error_, {})) + msg_id(". Drafts kept. ") + summary;
    window_.editor->go_error_.clear();
    window_.editor->status(summary, save_results_.skipped || unsaved || pending);
    saves_.clear();
    waiting_.clear();
    selection_->rows.clear();
    participants_.clear();
    batch_ = Batch::Idle;
    bool review = collection_saves_ && !closing && !stopping_;
    collection_saves_ = false;
    stopping_ = false;
    save_controls();
    if (review) show_collection();
    else collection_->plan = {};
    if (restoring_ && !closing) retry_dispatch();
}

void EditorTabs::resume_saves(bool skip) {
    if (batch_ != Batch::Paused || blocked()) return;
    auto &item = saves_.front();
    for (size_t i = 0; i < tabs_.size(); ++i) {
        auto &tab = *tabs_[i];
        if (tab.id_ != item.owner) continue;
        if (i != active_) return activate(i);
        if (tab.saving_) return tab.status("Wait for the save before resuming.");
        if (tab.space_after_.action == Editor::Transition::Batch) {
            if (!skip) return tab.retry_save();
            tab.clear_space();
        }
        // Only explicit Resume on the affected tab may adopt a merged
        // revision or a new destination selected during resolution.
        if (!skip) {
            if (plan_ && (item.revision != tab.revision_ || item.base.lock() != tab.document_))
                plan_->entries.at(item.index).selection.reset();
            item = {tab.id_, tab.generation_, tab.revision_, tab.document_, 0, false, item.index, item.copy};
        }
        break;
    }
    if (skip) skip_save();
    batch_ = Batch::Ready;
    save_controls();
    advance_saves();
}

void EditorTabs::skip_save() {
    if (plan_) batch_job(Operation::SkipBatch, saves_.front().index);
    ++save_results_.skipped;
    saves_.pop_front();
}

void EditorTabs::retry_dispatch() {
    if (!retry_) retry_ = Application::instance()->set_timeout(100, [this]() { retry_ = 0; dispatch(); });
}

void EditorTabs::advance_saves() {
    if (reviewing_batch() || batch_ == Batch::Idle || batch_ == Batch::Preparing || batch_ == Batch::Ending ||
        batch_ == Batch::Paused || batch_ == Batch::Manifest || tabs_.empty()) return;
    // Even the last completion may arrive behind another tab's modal or
    // asynchronous close. Do not change the active index underneath it.
    if (blocked()) return retry_dispatch();
    if (batch_ == Batch::Ready && !stopping_ && plan_ && plan_->needs_review) return show_batch(plan_, true);
    while (!saves_.empty()) {
        auto &item = saves_.front();
        auto found = std::find_if(tabs_.begin(), tabs_.end(), [&](auto &tab) { return tab->id_ == item.owner; });
        if (found == tabs_.end()) {
            skip_save();
            batch_ = Batch::Ready;
            continue;
        }
        auto &tab = **found;
        if (tab.saving_ || (tab.measuring_ && tab.measuring_->after == Editor::Transition::Batch)) return;
        if (stopping_) return finish_saves();
        if (window_.editor->saving_) return retry_dispatch();
        if (item.needs_review && tab.dirty()) batch_ = Batch::Attention;
        // Both picker.close() and DialogPanel::dismiss() precede their
        // affirmative callbacks. Observe cancellation on a later UI turn.
        if (batch_ == Batch::Running) {
            tab.status("Save cancelled. Resume or skip this document.");
            batch_ = Batch::Attention;
        }
        if (batch_ == Batch::Attention) {
            if (&tab != window_.editor) activate(found - tabs_.begin(), false);
            tab.go_error_.clear();
            batch_ = Batch::Paused;
            save_controls();
            return;
        }
        if (!tab.dirty() && !(collection_saves_ && tab.document_->path.empty())) ++save_results_.resolved;
        else if (item.generation != tab.generation_ || item.revision != tab.revision_ || item.base.lock() != tab.document_) {
            ++save_results_.skipped;
            tab.status("Changed since Save All. New edits kept.");
        } else {
            if ((!plan_ || item.copy || tab.document_->path.empty()) && &tab != window_.editor) activate(found - tabs_.begin(), false);
            batch_ = Batch::Running;
            if (plan_ && plan_->entries[item.index].selection) {
                const auto &selection = *plan_->entries[item.index].selection;
                tab.save_to(selection.path, Editor::Transition::Batch, item.copy, &selection, false, nullptr, {},
                            plan_->entries[item.index].output_bytes);
            } else if (item.copy) tab.choose_file(Editor::PickerMode::Copy, Editor::Transition::Batch);
            else if (plan_ && plan_->entries[item.index].choice == SaveBatch::Choice::Recreate && !tab.document_->unresolved)
                tab.save_to(plan_->entries[item.index].path, Editor::Transition::Batch, false, nullptr, false, nullptr,
                            Inspection{DiskChange::Deleted});
            else tab.save_document(false, Editor::Transition::Batch);
            if (!tab.saving_) retry_dispatch();
            return;
        }
        if (plan_) batch_job(Operation::SkipBatch, item.index);
        saves_.pop_front();
    }
    finish_saves();
}

// Check both before submitting a read and when it returns: a live tab may
// have acquired this file while the worker was decoding it.
bool EditorTabs::route_positions(const FileJob &job) {
    if (!job.picked || reading_positions_.empty()) return false;
    // A live tab is not proof that the reviewed descriptor still exists.
    const bool report = bool(reading_positions_.front().report);
    // Even automatic SZPOS1 hits must finish the pinned read before reuse.
    // verified_position controls explicit encoding validation in the decoder.
    const bool pinned = reading_positions_.front().versioned;
    if (pinned && (job.document.path.empty() || job.preview_encoding || !job.error.empty())) return false;
    const auto &file = *job.picked;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        auto &tab = *tabs_[i];
        if (!SzpontDesktop::DocumentLaunch::same_object(file.version, tab.document_->version)) {
            if (tab.document_->path != file.path && (job.path.empty() || tab.document_->path != job.path)) continue;
            failed_opens_.push_back({msg_id("Document replaced. Local buffer kept."), display_path(file.path), ":file"});
            return true;
        }
        // Reports carry the actual matched text. Resolve it in the live tab
        // instead of replacing local edits with a newly decoded disk copy.
        if (!report && (tab.dirty() || tab.saving_ || file.version.changes != tab.document_->version.changes ||
            !ClipboardScan::current(file) || tab.document_->inspect().change != DiskChange::Unchanged ||
            (pinned && (tab.document_->baseline.encoding != job.document.baseline.encoding ||
            job.document.inspect().change != DiskChange::Unchanged)))) {
            failed_opens_.push_back({msg_id("Open buffer differs from reviewed matches. Review again."), display_path(file.path), ":file"});
            return true;
        }
        activate(i);
        auto first = tab.positions_.size();
        tab.positions_.insert(tab.positions_.end(), reading_positions_.begin(), reading_positions_.end());
        tab.visit_position(first);
        return true;
    }
    return false;
}

void EditorTabs::dispatch() {
    advance_saves();
    if (reviewing_disk()) return;
    while (batch_ == Batch::Idle && !comparisons_.empty()) {
        if (blocked() || window_.editor->saving_ || (window_.editor->interactive_ &&
            window_.editor->interactive_->first == window_.editor->generation_)) return retry_dispatch();
        auto row = std::move(comparisons_.front());
        comparisons_.pop_front();
        auto *tab = source(row.owner);
        if (!tab || !row.matches(disk_row(*tab)) || tab->closing_ || tab->saving_) continue;
        for (size_t i = 0; i < tabs_.size(); ++i) if (tabs_[i].get() == tab) activate(i, false);
        tab->compare({}, false, &row);
        return retry_dispatch();
    }
    if (reviewing_batch() || (restoring_ && batch_ != Batch::Idle)) return;
    while (batch_ == Batch::Idle && !batch_conflicts_.empty()) {
        if (blocked() || window_.editor->saving_) return retry_dispatch();
        auto owner = batch_conflicts_.front();
        batch_conflicts_.pop_front();
        for (size_t i = 0; i < tabs_.size(); ++i) if (tabs_[i]->id_ == owner) {
            activate(i, false);
            tabs_[i]->compare();
            return retry_dispatch();
        }
    }
    // A recovery prompt owns the window focus scope. Keep subsequent results
    // in submission order until the prompt (or a picker) releases it.
    while ((advance_ || !arrivals_.empty() || (!relocating_ && !reading_selection_ &&
            (!queued_opens_.empty() || !failed_opens_.empty()))) && !tabs_.empty()) {
        if (blocked() || window_.editor->saving_) {
            retry_dispatch();
            return;
        }
        if (advance_) {
            advance_ = false;
            advance_restore();
            continue;
        }
        // Decode at most one picked document ahead of a recovery prompt.
        if (arrivals_.empty()) {
            if (queued_opens_.empty()) {
                window_.editor->status(msg_id("Skipped documents: ") + std::to_string(failed_opens_.size()), true);
                window_.editor->recents_->show_rows(std::move(failed_opens_), true);
                failed_opens_.clear();
                return;
            }
            auto [job, positions, reuse, project] = std::move(queued_opens_.front());
            queued_opens_.pop_front();
            if (project && !FileList::current(project, *job->picked)) {
                failed_opens_.push_back({msg_id("Project changed since preview"), display_path(job->picked->path), ":file"});
                continue;
            }
            reading_positions_ = std::move(positions);
            if (reuse && activate_clipboard(*job->picked)) continue;
            if (route_positions(*job)) continue;
            reading_project_ = std::move(project);
            job->store = std::make_shared<RecoveryStore>();
            reading_selection_ = true;
            io_.submit(std::move(job));
            return;
        }
        auto job = std::move(arrivals_.front());
        arrivals_.pop_front();
        if (job->op == Operation::CheckMove) {
            if (!job->error.empty()) window_.editor->status(job->error, true);
            else if (job->move.journal.filesystem) window_.editor->review_move(job->move, job->path);
            continue;
        }
        if (job->op == Operation::LoadBatch) {
            if (!job->error.empty()) window_.editor->status(job->error, true);
            if (job->batch->entries.empty()) continue;
            return show_batch(std::move(job->batch), false);
        }
        // The queue can wait behind a recovery or encoding dialog. Check the
        // held tree again before publishing decoded text or visiting a live tab.
        if (job->picked && reading_project_) {
            if (!FileList::current(reading_project_, *job->picked)) {
                reading_selection_ = false;
                reading_project_.reset();
                failed_opens_.push_back({msg_id("Project changed since preview"), display_path(job->picked->path), ":file"});
                continue;
            }
            if (!job->preview_encoding || !job->error.empty()) reading_project_.reset();
        }
        if (route_positions(*job)) {
            reading_selection_ = false;
            continue;
        }
        if (job->preview_encoding && job->error.empty()) {
            if (job->picked || job->reopen) reading_selection_ = false;
            if (job->view) advance_ = true; // Cancel skips this view, retaining its session record.
            auto project = job->picked ? std::move(reading_project_) : FileList::Project{};
            window_.editor->choose_encoding(std::move(job), [this, project](std::unique_ptr<FileJob> chosen) {
                if (project && !FileList::current(project, *chosen->picked)) {
                    failed_opens_.push_back({msg_id("Project changed since preview"), display_path(chosen->picked->path), ":file"});
                    return retry_dispatch();
                }
                if (chosen->picked) reading_project_ = project;
                if (chosen->picked || chosen->reopen) reading_selection_ = true;
                if (chosen->view) advance_ = false;
                io_.submit(std::move(chosen));
            });
            continue;
        }
        if (job->reopen) {
            reading_selection_ = false;
            accept_reopen(std::move(job));
            continue;
        }
        if (job->picked) {
            reading_selection_ = false;
            if (job->error.empty() && job->document.inspect().change != DiskChange::Unchanged)
                job->error = "File or folder changed. Select it again.";
            if (job->error.empty() && tabs_.size() >= session_limit &&
                std::none_of(tabs_.begin(), tabs_.end(), [&](const auto &tab) {
                    return tab->document_->same_identity(job->document);
                })) job->error = "Tab limit reached.";
            if (!job->error.empty()) {
                auto path = display_path(job->picked->path);
                failed_opens_.push_back({path.substr(path.rfind('/') + 1) + " — " + message_part(job->error), path, ":file"});
                continue;
            }
        }
        if (job->op == Operation::LoadSession) {
            loaded(*job);
            continue;
        }
        if (job->view) {
            advance_ = true;
            if (job->snapshot && std::find(offered_.begin(), offered_.end(), job->store) == offered_.end())
                offered_.push_back(job->store);
            // Relocations already checked the approved version on the worker
            // both before decoding and after the recovery scan.
            if (job->relocations.empty() && job->error.empty() && job->document.inspect().change != DiskChange::Unchanged)
                job->error = "File or folder changed during restore.";
            auto existing = std::find_if(tabs_.begin(), tabs_.end(), [&](const auto &tab) {
                return tab->document_->path == job->path || tab->document_->same_identity(job->document);
            });
            if (!job->relocations.empty()) {
                const auto &item = job->relocations.front();
                auto slot = std::find_if(skipped_views_.begin(), skipped_views_.end(), [&](const auto &entry) {
                    return entry.first == item.slot && entry.second.path == item.path;
                });
                if (slot == skipped_views_.end() || job->confirm || !tracking_)
                    job->error = "Session or candidate changed. Preview again.";
                else if (existing != tabs_.end() || std::any_of(skipped_views_.begin(), skipped_views_.end(),
                         [&](const auto &entry) { return entry.first != item.slot && entry.second.path == job->path; }))
                    job->error = "Destination already belongs to another tab.";
                else if (tabs_.size() >= session_limit && !placeholder_) job->error = "Tab limit reached.";
                if (!job->error.empty()) {
                    failed_opens_.push_back({message_part(job->error), display_path(item.original.path) + " → " + display_path(job->path), ":file"});
                    continue;
                }
                // Earlier unresolved slots have no visible tab yet. Insert the
                // new tab at its compacted index, keeping all live editors intact.
                size_t before = size_t(slot - skipped_views_.begin());
                size_t index = item.slot - std::min(item.slot, before);
                bool select = job->view->active;
                skipped_views_.erase(slot);
                accept(std::move(job));
                if (select) restored_active_ = window_.editor->id_;
                if (index < active_) {
                    std::rotate(tabs_.begin() + index, tabs_.begin() + active_, tabs_.begin() + active_ + 1);
                    active_ = index;
                    arrange(bounds());
                }
                continue;
            }
            const bool unavailable = !job->error.empty();
            if (unavailable && !job->snapshot && !job->reviewed) {
                missing_views_ = true;
                continue;
            }
            if (job->confirm || unavailable || (existing != tabs_.end() && job->snapshot && !job->reviewed)) {
                const char *reason = "Older session — file identity unknown";
                switch (job->inspection.change) {
                case DiskChange::Folder: reason = "Parent folder replaced"; break;
                case DiskChange::Replaced: reason = "Document replaced"; break;
                case DiskChange::Contents: reason = "Document edited outside SzpontEdit"; break;
                case DiskChange::Metadata: reason = "Document permissions or ownership changed"; break;
                default: break;
                }
                if (unavailable) reason = "Cannot restore document";
                else if (job->reviewed) reason = "File or folder changed again";
                else if (existing != tabs_.end()) reason = "Document already open";
                auto pending = std::shared_ptr<FileJob>(std::move(job));
                std::function<void()> copy;
                if (pending->snapshot) {
                    copy = [this, pending]() {
                        auto &target = destination();
                        ++target.generation_;
                        auto &snapshot = *pending->snapshot;
                        if (!snapshot.document.path.empty()) snapshot.detach();
                        target.install(std::move(snapshot.document), &snapshot.buffer, pending->store);
                        if (pending->view->active) restored_active_ = target.id_;
                        if (target.document_->unresolved) target.pending_notice();
                        else target.status("Recovered copy. Use Save as to choose a destination.");
                    };
                }
                auto message = pending->path + "\n" + (unavailable ? message_part(pending->error) :
                    existing != tabs_.end() ? msg_id("Keep the open tab?") : msg_id("Open the current disk version?"));
                const bool interrupted = pending->snapshot && pending->snapshot->document.unresolved;
                if (interrupted) message += msg_id("\nInterrupted save: ") + pending->snapshot->document.unresolved->target.path;
                message += msg_id("\nCancel skips this tab and keeps recovery data.");
                window_.editor->dialog_->present(reason, message,
                    unavailable ? "Retry" : existing != tabs_.end() ? "Keep tab" : "Open current",
                    [this, pending, unavailable]() {
                        advance_ = false;
                        pending->confirm = false;
                        pending->entry = {};
                        pending->error.clear();
                        if (unavailable) pending->reviewed.reset();
                        else pending->reviewed = std::make_unique<Document>(std::move(pending->document));
                        pending->document = {};
                        io_.submit(std::make_unique<FileJob>(std::move(*pending)));
                    }, interrupted ? "Recover save" : "Restore copy", std::move(copy));
                continue;
            }
            skipped_views_.pop_back();
            // Only now has the approved image survived both checks. Leave
            // the snapshot on disk and its lease in offered_ until scan ends.
            if (job->reviewed && job->snapshot && !job->snapshot->document.unresolved) job->snapshot.reset();
            if (existing != tabs_.end()) {
                if (job->view->active) restored_active_ = (*existing)->id_;
                continue;
            }
        }
        bool select = job->view && job->view->active;
        accept(std::move(job));
        if (select) restored_active_ = window_.editor->id_;
    }
}

Editor &EditorTabs::destination() {
    auto &current = *window_.editor;
    if (!placeholder_ || current.revision_ || current.dirty() || !current.document_->path.empty()) add();
    placeholder_ = false;
    return *window_.editor;
}

void EditorTabs::accept(std::unique_ptr<FileJob> job) {
    if (job->op == Operation::Claim) {
        if (!job->snapshot) {
            offered_.clear();
            if (!job->recovery_error.empty()) window_.editor->status(job->recovery_error, true);
            return;
        }
        // Keep even skipped sessions locked until this scan is exhausted.
        offered_.push_back(job->store);
        if (!job->snapshot->document.path.empty() &&
            std::any_of(skipped_views_.begin(), skipped_views_.end(), [&](const auto &skipped) {
                return skipped.second.path == job->snapshot->document.path;
            })) job->snapshot->detach();
        for (auto &tab : tabs_) {
            if (tab->document_->same_identity(job->snapshot->document)) {
                job->snapshot->detach();
                break;
            }
        }
        scan();
    } else {
        if (!job->error.empty()) {
            job->error = message_part(job->error) + " " + job->path;
            std::fprintf(stderr, "SzpontEdit: %s\n", render(job->error).c_str());
            if (!job->snapshot || job->reviewed) return window_.editor->status(job->error, true);
        } else {
            for (size_t i = 0; i < tabs_.size(); ++i) {
                auto &live = *tabs_[i];
                if (!live.document_->same_identity(job->document)) continue;
                activate(i);
                if (!job->recent_source || job->inspection.change == DiskChange::Replaced ||
                    job->recent_source->path == job->path) return;
                // A live tab owns its edits, undo stack and recovery lease. Use
                // the normal move handler rather than installing the disk copy.
                if (live.document_->path == job->path)
                    return live.remember_recent(*job, std::move(job->reviewed));
                if (live.document_->path != job->recent_source->path || live.saving_ || live.closing_ || live.modal())
                    return live.status("Document already open. Finish the current operation and locate it again.", true);
                live.reset_move();
                ++live.generation_;
                auto move = live.request(Operation::FollowRename);
                move->picked = job->picked;
                move->watch_serial = live.watch_serial_;
                move->recent_source = job->recent_source;
                move->requested_at = job->requested_at;
                move->skip_position = job->skip_position;
                move->reviewed = std::move(job->reviewed);
                return io_.submit(std::move(move));
            }
        }
    }
    auto &tab = job->op == Operation::Claim ? *window_.editor : destination();
    if (job->picked) tab.positions_ = std::move(reading_positions_);
    job->owner = tab.id_;
    if (job->op == Operation::Open) ++tab.generation_;
    job->generation = tab.generation_;
    job->revision = tab.revision_;
    job->base = tab.document_;
    tab.complete(std::move(job));
}

// Approval is revision-specific. Do not retire even a discarded buffer until
// every document has agreed to close; Cancel or a failed save ends the chain.
void EditorTabs::close_all() {
    if (window_.editor->saving_) return window_.editor->transition(Editor::Transition::Window);
    for (size_t i = 0; i < tabs_.size(); ++i) {
        auto &tab = *tabs_[i];
        if (tab.saving_ || (tab.dirty() && (tab.approved_ != negotiation_ || tab.approved_revision_ != tab.revision_))) {
            committing_ = false;
            activate(i, false);
            tab.transition(Editor::Transition::Window);
            return;
        }
    }
    // Freeze the complete layout before teardown starts removing tabs.
    if (!committing_) checkpoint(window_active_);
    committing_ = true;
    window_.editor->finish_close();
}

void EditorTabs::approve(Editor &editor) {
    editor.approved_ = negotiation_;
    editor.approved_revision_ = editor.revision_;
    close_all();
}

void EditorTabs::closed(Editor &editor) {
    const bool remember = !committing_ && !editor.document_->path.empty();
    if (remember && editor.document_->version.filesystem && editor.document_->parent.filesystem) {
        auto job = std::move(editor.pending_close_);
        bool discarded = editor.dirty() && !(editor.keep_review_ && editor.conflict_);
        auto &view = job->reopen.emplace(*editor.document_, *editor.text_, discarded).view;
        if (!discarded) editor.bookmarks_.save(view, editor.buffer_.text);
        if (!explicit_files_ || editor.marks_managed_) archive_marks(view);
        submit_profile(std::move(job));
    }
    if (tabs_.size() == 1) stop_saves(true);
    else if (batch_ == Batch::Paused && saves_.front().owner == editor.id_) {
        batch_ = Batch::Ready;
        save_controls();
    }
    editor.shutdown();
    remove_child(editor.tab_);
    remove_child(tabs_[active_]);
    tabs_.erase(tabs_.begin() + active_);
    window_.editor = nullptr;
    if (tabs_.empty()) {
        checkpoint();
        if (remember) {
            add();
            placeholder_ = true;
            return window_.editor->status("Document closed. Ctrl+Shift+T to reopen.");
        }
        return window_.close();
    }
    activate(std::min(active_, tabs_.size() - 1), !committing_);
    checkpoint();
    if (committing_) close_all();
}

void EditorWindow::on_focus_in(Event &) {
    if (editor) editor->check_disk();
    focus_ready();
}

void EditorWindow::focus_ready() {
    if (ready_reported_ || !editor || !editor->focus_editor()) return;
    ready_reported_ = true;
    std::printf("[SzpontEdit] Editor ready\n");
    std::fflush(stdout);
}

void EditorWindow::on_key_down(KeyEvent &event) {
    if (review_disk && event.keysym() == XK_F7 && event.modifiers().ctrl) {
        review_disk();
        event.accept();
        return;
    }
    if (editor) editor->shortcut(event);
}

class EditorSession {
public:
    explicit EditorSession(Application &app) : app_(app) {
        region_ = ThemeManager::instance().region_changed.connect([this](const auto &region) {
            const bool next = polish(*region);
            const bool changed = std::exchange(polish_, next) != next;
            for (auto &entry : windows_) if (!entry.window->closed) entry.tabs->translate(changed);
        });
        // The backend has one filter for the entire display. Route shortcuts
        // before TextArea or the window focus chain consumes Tab.
        X11Backend::instance().set_raw_event_filter([this](const void *native) {
            const auto &event = *static_cast<const XEvent *>(native);
            if (event.type != KeyPress) return false;
            for (auto &entry : windows_) {
                auto *data = static_cast<X11WindowData *>(entry.window->backend_handle());
                if (data && data->x_win == event.xkey.window) return entry.tabs->shortcut(event.xkey);
            }
            return false;
        });
    }

    ~EditorSession() {
        ThemeManager::instance().region_changed.disconnect(region_);
        X11Backend::instance().set_raw_event_filter({});
        // Application exits immediately after unregistering the last window.
        if (cleanup_) app_.cancel_timer(cleanup_);
        for (auto &entry : windows_) entry.tabs->shutdown();
    }

    bool start(const std::vector<std::string> &paths, Position position,
               FileList selection = {}, bool compare = false) {
        if (compare) return create(nullptr, {}, &selection, true);
        if (!selection.files.empty() || !selection.problems.empty() || !selection.folders.empty()) return create(nullptr, position, &selection);
        if (paths.empty()) return create(nullptr, {});
        bool opened = false;
        for (const auto &path : paths) {
            if (create(&path, position)) opened = true;
        }
        return opened;
    }

private:
    bool create(const std::string *path, Position position,
                FileList *selection = nullptr, bool compare = false) {
        auto window = std::make_shared<EditorWindow>();
        auto tabs = std::make_shared<EditorTabs>(*window, buffer_budget_);
        if (!window->backend_handle() || !tabs->ready()) {
            if (tabs->ready()) tabs->shutdown();
            std::fprintf(stderr, "SzpontEdit: cannot start editor for %s\n", path ? path->c_str() : "Untitled");
            return false;
        }
        windows_.push_back({window, tabs});
        window->set_app_id("szpontedit");
        window->set_root_widget(tabs);
        window->set_file_drop_handler([this](const auto &paths) {
            return !paths.empty() && start(paths, {});
        });
        window->on_close.connect([this, current = window.get()]() {
            current->closed = true;
            // close() still needs the native window, and the last tab's I/O
            // callback may still be on the stack. Reap on the next UI turn.
            if (cleanup_) return;
            cleanup_ = app_.set_timeout(0, [this]() {
                cleanup_ = 0;
                for (auto it = windows_.begin(); it != windows_.end();) {
                    if (!it->window->closed) { ++it; continue; }
                    it->tabs->shutdown();
                    it = windows_.erase(it);
                }
            });
        });
        if (selection || path) tabs->restore(false, true);
        if (compare) tabs->open_comparison(selection->files[0], selection->files[1]);
        else if (selection && (selection->matches || !selection->problems.empty() || !selection->folders.empty())) tabs->review_collection(std::move(*selection));
        else if (selection) tabs->open_selected(selection->files, position, std::move(selection->positions), selection->project);
        else if (path) tabs->open(*path, position);
        else tabs->restore(true);
        window->show();
        return true;
    }

    struct Entry {
        std::shared_ptr<EditorWindow> window;
        std::shared_ptr<EditorTabs> tabs;
    };
    Application &app_;
    bool polish_{polish()};
    ConnectionId region_{};
    BufferHistory::Budget buffer_budget_;
    std::vector<Entry> windows_;
    TimerId cleanup_{};
};

} // namespace

int main(int argc, char **argv) {
    namespace Launch = SzpontDesktop::DocumentLaunch;
    const bool approved = Launch::present(argc, argv);
    FileList selection;
    Position position;
    int file = approved ? 2 : 1;
    if (!approved && argc > 1) {
        std::string_view arg(argv[1]);
        const auto option = arg.substr(0, arg.find('='));
        if (option == "--files0-from" || option == "--positions0-from" || option == "--match-report-from" || option == "--base-directory") {
            std::string source, base;
            bool positions = false, report = false;
            for (; file < argc; ++file) {
                std::string_view argument(argv[file]);
                auto split = argument.find('=');
                if (split == argument.npos || split + 1 == argument.size()) break;
                auto key = argument.substr(0, split);
                if (key == "--base-directory" && base.empty()) base = argument.substr(split + 1);
                else if ((key == "--files0-from" || key == "--positions0-from" || key == "--match-report-from") && source.empty()) {
                    source = argument.substr(split + 1);
                    positions = key == "--positions0-from";
                    report = key == "--match-report-from";
                } else break;
            }
            if (file != argc || source.empty()) {
                std::fprintf(stderr, "Usage: szpontedit [--base-directory=DIR] (--files0-from=FILE | --positions0-from=FILE)\n       szpontedit --match-report-from=FILE (- for stdin)\n");
                return 2;
            }
            if (auto error = selection.read_from(source, positions, nullptr, nullptr, base, nullptr, nullptr, report)) {
                std::fprintf(stderr, "SzpontEdit: %s\n", error);
                return 2;
            }
        }
    }
    const bool compare = file < argc && std::string_view(argv[file]) == "--compare";
    if (compare) ++file;
    const bool positioned = !compare && file < argc && argv[file][0] == '+';
    const int location = file;
    if (positioned) ++file;
    const bool separator = file < argc && std::strcmp(argv[file], "--") == 0;
    if (separator) ++file;
    if (compare && (argc - file != 2 || !*argv[file] || !*argv[file + 1])) {
        std::fprintf(stderr, "Usage: szpontedit --compare [--] editable-file source-file\n");
        return 2;
    }
    if (approved && (!separator || !Launch::decode(argc, argv, file, "/usr/bin/szpontedit", selection.files))) {
        std::fprintf(stderr, "SzpontEdit: invalid document launch metadata\n");
        return 2;
    }
    if (compare && !approved) {
        // Pin both CLI operands before either asynchronous read starts.
        for (int i = file; i < argc; ++i) {
            FilePicker::OpenFile input{argv[i], {}, {}};
            if (input.path.front() != '/') {
                char cwd[PATH_MAX];
                if (!getcwd(cwd, sizeof(cwd))) {
                    std::fprintf(stderr, "SzpontEdit: current directory unavailable\n");
                    return 1;
                }
                input.path = std::string(cwd) + "/" + input.path;
            }
            auto slash = input.path.rfind('/');
            struct stat st{};
            if (szpont_lversion(input.path.substr(0, slash ? slash : 1).c_str(), &input.parent) ||
                szpont_lversion(input.path.c_str(), &input.version) || lstat(input.path.c_str(), &st) ||
                !S_ISREG(st.st_mode) || access(input.path.c_str(), R_OK)) {
                std::fprintf(stderr, "SzpontEdit: expected a readable regular file: %s\n", display_path(input.path).c_str());
                return 1;
            }
            selection.files.push_back(std::move(input));
        }
    }
    if (compare && Launch::same_object(selection.files[0].version, selection.files[1].version)) {
        std::fprintf(stderr, "SzpontEdit: select two different documents\n");
        return 2;
    }
    if (positioned && (argc - file != 1 || !*argv[file] || !parse_position(argv[location] + 1, position))) {
        std::fprintf(stderr, "Usage: szpontedit [--] [file ...] or szpontedit +line[:column] [--] file (numbers start at 1)\n");
        return 2;
    }
    Application app(argc, argv);
    if (!X11Backend::instance().display()) return 1;
    EditorSession session(app);
    if (!session.start(std::vector<std::string>(argv + file, argv + argc), position, std::move(selection), compare)) return 1;
    return app.exec();
}
