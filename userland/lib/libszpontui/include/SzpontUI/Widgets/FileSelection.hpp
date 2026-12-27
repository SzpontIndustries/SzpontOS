#pragma once

#include <SzpontUI/Platform/X11Backend.hpp>
#include <set>
#include <utility>

namespace SzpontUI {

// Read-only document selection. A cut is provenance, never permission to move.
struct FileSelection {
    static constexpr auto native = "application/x-szponter-file-v1";
    static constexpr auto search_cut = "application/x-szponter-search-cut-v1";
    static constexpr auto gnome = "x-special/gnome-copied-files";
    static constexpr auto uris = "text/uri-list";
    enum class Error { Invalid, TooMany };
    bool cut{};
    size_t duplicates{};
    std::vector<X11Backend::FileSource> files;
    std::vector<file_version_t> parents; // Present only for a Szponter search cut.

    static bool document_path(std::string_view path) {
        return path.find_first_of("\r\n\t") == path.npos;
    }

    // Reuse the backend's local authority, percent escape, UTF-8 and component
    // checks. Unlike a file transfer, a document must not end in a slash.
    static bool local_uri(std::string_view uri, std::string &path) {
        if (uri.empty() || uri.back() == '/' || uri.find_first_of("\r\n\"<>[]\\^`{|}") != uri.npos) return false;
        X11Backend::FileOffer parsed;
        if (!X11Backend::decode_files(uris, uri, parsed) || !document_path(parsed.files.front().path)) return false;
        path = std::move(parsed.files.front().path);
        return true;
    }

    // Do not silently truncate a selection or retry malformed versioned data
    // as an unversioned list. Preserve the first occurrence of each URI.
    static std::optional<Error> decode(const X11Backend::SelectionData &data, size_t limit, FileSelection &out) {
        std::string_view bytes(data.bytes);
        if (bytes.size() > X11Backend::clipboard_limit) return Error::Invalid;
        FileSelection result;
        if (data.format == native || data.format == search_cut) {
            std::string_view directory_tokens;
            if (data.format == search_cut) {
                auto separator = bytes.find('\0');
                if (separator == bytes.npos) return Error::Invalid;
                directory_tokens = bytes.substr(separator + 1);
                bytes = bytes.substr(0, separator);
            }
            X11Backend::FileOffer offer;
            if (!X11Backend::decode_files(native, bytes, offer)) return Error::Invalid;
            if (offer.files.size() > limit) return Error::TooMany;
            if (data.format == search_cut) {
                if (!offer.cut || directory_tokens.size() != 8 + 24 * offer.files.size()) return Error::Invalid;
                directory_tokens.remove_prefix(8); // Transfer journal ID is irrelevant to document selection.
                auto token = [&] {
                    unsigned long value{};
                    for (unsigned i = 0; i < 8; ++i)
                        value |= static_cast<unsigned long>(static_cast<unsigned char>(directory_tokens[i])) << (8 * i);
                    directory_tokens.remove_prefix(8);
                    return value;
                };
                for (size_t i = 0; i < offer.files.size(); ++i) {
                    file_version_t parent{token(), token(), token(), 0};
                    if (!parent.filesystem) return Error::Invalid;
                    result.parents.push_back(parent);
                }
            }
            for (const auto &file : offer.files) if (!document_path(file.path)) return Error::Invalid;
            result.cut = offer.cut;
            result.files = std::move(offer.files);
        } else {
            if (bytes.find('\0') != bytes.npos) return Error::Invalid;
            auto line = [&] {
                auto end = bytes.find('\n');
                auto value = bytes.substr(0, end);
                bytes.remove_prefix(value.size() + (end != bytes.npos));
                if (!value.empty() && value.back() == '\r') value.remove_suffix(1);
                return value;
            };
            if (data.format == gnome) {
                auto action = line();
                if (action != "copy" && action != "cut") return Error::Invalid;
                result.cut = action == "cut";
            } else if (data.format != uris) return Error::Invalid;
            std::set<std::string> seen;
            size_t count = 0;
            while (!bytes.empty()) {
                auto uri = line();
                if (data.format == uris && (uri.empty() || uri.front() == '#')) continue;
                if (++count > 16384) return Error::TooMany;
                std::string path;
                if (!local_uri(uri, path)) return Error::Invalid;
                if (!seen.insert(path).second) { ++result.duplicates; continue; }
                if (result.files.size() == limit) return Error::TooMany;
                result.files.push_back({std::move(path), {}});
            }
        }
        if (result.files.empty()) return Error::Invalid;
        out = std::move(result);
        return {};
    }
};

} // namespace SzpontUI
