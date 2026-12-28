/* Independent, leased export checkpoints. */
#pragma once

#include "szpontcalc_portable.hpp"
#include "szpontcalc_csv.hpp"

namespace CalcDocument {

enum class Output { Save, SaveCopy, Review, Version, Work, Rows, Text, Tsv, Csv, Template };

struct ExportData {
    Output mode{};
    std::string bytes;
    size_t id{};
    std::vector<size_t> marks;
    TextEncoding encoding{TextEncoding::Utf8};
    bool bom{};
    CsvFormat csv{};
    Target source{};

    bool independent() const { return mode >= Output::Work && mode <= Output::Csv; }
    const char *charset() const { return bom ? "UTF-8 + BOM" : encoding_name(encoding); }
    std::string description() const {
        if (mode == Output::Work) return Msg::szpontcalc_working_copy();
        std::string format = mode == Output::Rows ? Msg::szpontcalc_worksheet() :
            mode == Output::Csv ? csv.description() : mode == Output::Tsv ? "TSV" : "TXT";
        return format + " · " + charset() + " · " + Msg::calculations(marks.size());
    }
};

// Before rename, record the staged inode alongside the previous binding.
// Neither a recovered path nor its old version is an overwrite approval.
class ExportJournal {
    Draft lease_;
    static constexpr size_t limit = Portable::limit + max_rows * sizeof(size_t) + 16384;
    struct Record {
        ExportData image;
        Target staged{};
        file_version_t previous{};
        bool published{};

        bool decode(const std::string &data) {
            if (data.size() < 16 || data.compare(0, 8, "SZEXP001")) return false;
            size_t end = data.size() - sizeof(size_t), pos = 8, sum;
            std::memcpy(&sum, data.data() + end, sizeof(sum));
            if (sum != HistoryCodec::checksum(std::string_view(data).substr(0, end))) return false;
            auto get = [&](size_t &n) {
                if (end - pos < sizeof(n)) return false;
                std::memcpy(&n, data.data() + pos, sizeof(n));
                pos += sizeof(n);
                return true;
            };
            auto version = [&](file_version_t &v) {
                return get(v.filesystem) && get(v.inode) && get(v.generation) && get(v.changes);
            };
            auto target = [&](Target &t) {
                size_t n;
                file_version_t v{};
                if (!version(t.parent) || !version(v) || !get(n) || n > 4096 || n > end - pos) return false;
                t.path.assign(data, pos, n);
                pos += n;
                if (!n) return !v.filesystem;
                if (!t.parent.filesystem || !v.filesystem || t.path.front() != '/' ||
                    t.path.find('\0') != t.path.npos || !SzpontUI::Utf8::valid(t.path)) return false;
                t.version = v;
                return true;
            };
            size_t mode, encoding, bom, column, point, count, phase;
            if (!get(image.id) || !get(mode) || mode < size_t(Output::Work) || mode > size_t(Output::Csv) ||
                !get(encoding) || !encoding || encoding > size_t(TextEncoding::Iso88592) ||
                !get(bom) || bom > 1 || (bom && encoding != size_t(TextEncoding::Utf8)) ||
                !get(column) || (column != ',' && column != ';') || !get(point) || (point != ',' && point != '.') ||
                !get(count) || count > max_rows || (!count && mode != size_t(Output::Work))) return false;
            image.mode = Output(mode);
            image.encoding = TextEncoding(encoding);
            image.bom = bom;
            image.csv = {char(column), char(point)};
            image.marks.resize(count);
            for (auto &index : image.marks) if (!get(index) || index >= max_rows) return false;
            if (!target(image.source) || !target(staged) || !version(previous) || !get(phase) || phase > 1 ||
                (phase && !staged.version) || pos == end || end - pos > (image.mode == Output::Work ?
                    Portable::limit : image.mode == Output::Rows ? max_bytes : max_transfer_bytes)) return false;
            published = phase;
            image.bytes.assign(data, pos, end - pos);
            return true;
        }
    };

    static std::string encode(const ExportData &image, const Target &staged, file_version_t previous, bool published) {
        std::string data = "SZEXP001";
        auto put = [&](size_t n) { data.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        auto version = [&](file_version_t v) { put(v.filesystem); put(v.inode); put(v.generation); put(v.changes); };
        auto target = [&](const Target &t) {
            version(t.parent); version(t.version.value_or(file_version_t{})); put(t.path.size()); data += t.path;
        };
        put(image.id); put(size_t(image.mode)); put(size_t(image.encoding)); put(image.bom);
        put(image.csv.column); put(image.csv.point); put(image.marks.size());
        for (auto index : image.marks) put(index);
        target(image.source); target(staged); version(previous); put(published);
        data += image.bytes;
        put(HistoryCodec::checksum(data));
        return data;
    }

public:
    std::string plan_intent(SavePlan &plan, const ExportData &image, const Target &dest) const {
        return plan.add(lease_.file_, encode(image, dest, {}, false).size());
    }

    bool store(const ExportData &image, const Target &staged = {}, file_version_t previous = {}, bool published = false,
               std::string *detail = nullptr) {
        std::string dir;
        file_version_t parent{};
        if (!lease_.finish_removal() || !Draft::directory(dir, parent)) {
            if (detail) *detail = failure(errno ? errno : EACCES);
            return false;
        }
        auto &file = lease_.file_;
        auto path = dir + "/export-" + std::to_string(image.id);
        if (!file.version) file = {path, parent, std::nullopt};
        else if (file.path != path || !same(file.parent, parent)) return false;
        auto data = encode(image, staged, previous, published);
        if (data.size() > limit) return false;
        if (data == lease_.unsynced_) {
            auto error = confirm_sync(file);
            if (detail) *detail = error;
            if (error.empty()) lease_.unsynced_.clear();
            return error.empty();
        }
        bool installed;
        auto error = save_sheet(file, data, installed, &lease_.lease_);
        if (detail) *detail = error;
        if (installed) lease_.unsynced_ = error.empty() ? std::string{} : std::move(data);
        return error.empty();
    }

    bool recover(ExportData &image, Target &sync) {
        std::vector<Target> files;
        if (!Draft::scan(files, "export-")) return false;
        for (const auto &file : files) {
            Record record;
            Draft candidate;
            if (!candidate.acquire(file, record, nullptr, limit) ||
                file.path != folder(file.path) + "/export-" + std::to_string(record.image.id)) continue;
            lease_ = std::move(candidate);
            image = std::move(record.image);
            if (record.staged.version) {
                // A crash may have interrupted the rename. Only a provably
                // unchanged original binding permits a new picker attempt.
                auto old = record.staged;
                old.version = record.previous;
                file_version_t parent{}, now{};
                bool unchanged = record.previous.filesystem ? current(old) :
                    !szpont_lversion(folder(old.path).c_str(), &parent) && same(parent, old.parent) &&
                    szpont_lversion(old.path.c_str(), &now) && errno == ENOENT;
                if (record.published || !unchanged) sync = std::move(record.staged);
            }
            return true;
        }
        return false;
    }

    bool discard() { return lease_.discard(); }
    bool installed() const { return lease_.file_.version.has_value(); }
};
} // namespace CalcDocument
