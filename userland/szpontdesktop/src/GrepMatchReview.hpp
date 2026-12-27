#pragma once

struct GrepMatchReview : GrepMatchReport {
    struct Source {
        std::vector<Record *> rows;
        file_version_t version{};
        bool checked{}, valid{};
    };
    std::map<std::pair<View, View>, Source> sources;

    Source &source(const Record &r) { return sources[{r.path, r.encoding}]; }

    void index() {
        for (auto &r : records) source(r).rows.push_back(&r);
        for (auto &[key, file] : sources)
            std::sort(file.rows.begin(), file.rows.end(), [](const Record *a, const Record *b) {
                return std::tie(a->position.line, a->start) < std::tie(b->position.line, b->start);
            });
    }

    // Compare full lines when present (already range-checked during parsing),
    // otherwise begin at the requested scalar. No source line is buffered.
    bool scan(int fd, size_t size, Source &file) {
        const auto &rows = file.rows;
        const auto encoding = rows.front()->encoding;
        auto page = rows.front()->page();
        for (auto *r : rows) r->fresh = false;
        size_t line = 1, next = 0, scalar = 0;
        Szponter::EditorColumn columns;
        struct Pending { Record *row; View remaining; bool whole; };
        std::vector<Pending> pending;
        bool cr = false, nonempty = false;
        auto compare = [&](unsigned cp) {
            size_t column = cp ? columns.push(cp) : columns.end_column();
            while (next < rows.size() && rows[next]->position.line == line) {
                auto &r = *rows[next];
                bool whole = r.context() || with_lines;
                if (!whole && r.start > scalar && cp) break;
                ++next;
                if (whole || (r.start == scalar && r.position.column == column))
                    pending.push_back({&r, whole ? r.text : r.match, whole});
            }
            pending.erase(std::remove_if(pending.begin(), pending.end(), [&](Pending &p) {
                if (p.remaining.empty()) {
                    p.row->fresh = !p.whole || !cp;
                    return true;
                }
                size_t bytes = 0;
                if (!cp || SzpontUI::StringUtils::decode_utf8(p.remaining, bytes) != cp) return true;
                p.remaining.remove_prefix(bytes);
                return false;
            }), pending.end());
            ++scalar;
        };
        auto finish = [&] {
            compare(0);
            columns = {};
            scalar = 0;
            nonempty = false;
            ++line;
        };
        auto consume = [&](unsigned cp) {
            if (!cp) return false;
            if (cp == '\r' || cp == '\n') {
                if (!cr || cp != '\n') finish();
                cr = cp == '\r';
            } else {
                cr = false;
                nonempty = true;
                if (!pending.empty() || (next < rows.size() && rows[next]->position.line == line)) compare(cp);
            }
            return true;
        };
        Szponter::DocumentDecoder decoder;
        for (size_t offset = 0; offset < size;) {
            char *data = decoder.data();
            size_t n = std::min(size - offset, decoder.block_size - 2);
            for (size_t got = 0; got < n;) {
                ssize_t count = read(fd, data + got, n - got);
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) return false;
                got += count;
            }
            if (page) {
                for (unsigned char byte : View(data, n)) if (!consume(page->decode(byte))) return false;
                offset += n;
                continue;
            }
            // grep also supports explicitly specified BOM-less UTF-16.
            size_t prefix = 0;
            if (!offset) {
                View bom = encoding == "UTF-16LE" ? "\xff\xfe" : encoding == "UTF-16BE" ? "\xfe\xff" : "";
                View block(data, n);
                if (Utf16::has_bom(block)) {
                    if (block.substr(0, 2) != bom) return false;
                } else if (!bom.empty()) {
                    prefix = bom.size();
                    memmove(data + prefix, data, n);
                    memcpy(data, bom.data(), prefix);
                }
            }
            offset += n;
            if (!decoder.consume(n + prefix, offset == size, consume)) return false;
        }
        if (nonempty) finish();
        return true;
    }

    bool verify(size_t index, const Document &doc) {
        auto &r = records[hits[index]];
        auto &file = source(r);
        auto same = [&](const file_version_t &v) {
            return DocumentLaunch::same_object(v, doc.version) && v.changes == doc.version.changes;
        };
        if (!file.checked) {
            file.checked = true;
            file.valid = false;
            file.version = doc.version;
            int fd;
            do fd = open(doc.path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
            while (fd < 0 && errno == EINTR);
            if (fd < 0) return false;
            struct stat st{};
            file_version_t token{};
            bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0 &&
                      !fversion(fd, &token) && same(token) && scan(fd, st.st_size, file) &&
                      !fversion(fd, &token) && same(token);
            file.valid = !close(fd) && ok;
        }
        return file.valid && same(file.version) && r.fresh && doc.current();
    }

    static std::string preview(View text) {
        std::string out;
        for (size_t i = 0; i < text.size();) {
            if (out.size() >= 240) return out + "…";
            auto start = i;
            unsigned cp = SzpontUI::StringUtils::decode_utf8(text, i);
            if (cp < 32 || (cp >= 127 && cp <= 159) || (cp >= 0x2028 && cp <= 0x202e) ||
                (cp >= 0x2066 && cp <= 0x2069) || cp == 0x200e || cp == 0x200f) {
                char escape[12];
                snprintf(escape, sizeof(escape), "\\u%04x", cp);
                out += escape;
            } else out += text.substr(start, i - start);
        }
        return out;
    }

    bool inspect(size_t index, View filter, std::string &label) const {
        auto &hit = records[hits[index]];
        bool found = label.find(filter) != View::npos || hit.match.find(filter) != View::npos ||
                     hit.encoding.find(filter) != View::npos || hit.text.find(filter) != View::npos;
        label += " [" + std::string(hit.encoding) + "] match: " + preview(hit.match);
        auto append = [&](const Record &r) {
            found |= r.text.find(filter) != View::npos;
            label += r.context() ? "\n    - " : "\n    > ";
            label += std::to_string(r.position.line) + (r.fresh ? ": " : " (stale): ") + preview(r.text);
        };
        for (size_t j = hit.before; j < hit.first; ++j) append(records[j]);
        if (with_lines) append(hit);
        for (size_t j = hit.last; j < hit.after; ++j) append(records[j]);
        return found;
    }
};
