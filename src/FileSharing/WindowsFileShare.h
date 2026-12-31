#include <iiFileProviderStorage.h>
#include <iiFileProviderPresentation.h>
#pragma once
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <cstdint>
#include <filesystem>
#include <format>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <memory>
#include <vector>

namespace iiWebServer::windows_files {
inline bool safeEntry(const std::string& name) {
    return ii::core::valid_utf8(name) && !name.empty() && name != "." && name != ".." && !name.starts_with(".iiwebserver-")
        && !iiFileProvider::native::Presentation::isControlFile(iiFileProvider::fsio::path(name))
        && !name.contains('/') && !name.contains('\\') && !name.contains(':') && !name.contains('\0');
}
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE handle) : value(handle) {}
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
inline std::unique_ptr<Handle> open(const std::string& path, DWORD access, bool directory) {
    const auto native = iiFileProvider::fsio::path(path).make_preferred();
    auto result = std::make_unique<Handle>(iiFileProvider::native::createFile(native.c_str(), access,
        FILE_SHARE_READ | (directory ? FILE_SHARE_WRITE : 0), nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (result->value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(result->value, &info)
        || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        || bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory) return {};
    return result;
}
inline std::uint64_t id(const BY_HANDLE_FILE_INFORMATION& info) {
    return (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
}
inline std::string version(const BY_HANDLE_FILE_INFORMATION& info) {
    const auto ticks = (std::uint64_t(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime;
    const auto size = (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    return std::format("{}:{}:{}:{}",info.dwVolumeSerialNumber,id(info),size,ticks);
}
// Keep every parent open without delete sharing while operating on descendants.
struct Path {
    std::vector<std::unique_ptr<Handle>> parents;
    std::string absolute;
    bool pin(const std::string& root, const std::string& relative, std::uint64_t device, std::uint64_t inode) {
        auto first = open(root, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, true);
        BY_HANDLE_FILE_INFORMATION info{};
        if (!first || !GetFileInformationByHandle(first->value, &info)
            || info.dwVolumeSerialNumber != device || id(info) != inode) return false;
        parents.push_back(std::move(first)); absolute = root;
        if (!relative.empty()) for (const auto& part : ii::core::split_fields(relative, '/')) {
            absolute = iiFileProvider::fsio::text(iiFileProvider::fsio::path(absolute)/iiFileProvider::fsio::path(part));
            auto parent = open(absolute, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, true);
            if (!parent) return false;
            parents.push_back(std::move(parent));
        }
        return true;
    }
};
inline ii::json::Object handle(const std::string& root, std::uint64_t device, std::uint64_t inode,
                         const ii::json::Object& request) {
    const auto op = request.field("op").text(), path = request.field("path").text();
    const auto parent = path.contains('/') ? path.substr(0,path.rfind('/')) : std::string();
    Path pinned;
    if (!pinned.pin(root, op == "list" ? path : parent, device, inode)) return protocol::error("not_directory");
    const auto absolute = path.empty() ? root : iiFileProvider::fsio::text(iiFileProvider::fsio::path(root)/iiFileProvider::fsio::path(path));
    if (op == "list") {
        const auto offset = request.contains("cursor") ?
            ii::core::parse_integer<std::int64_t>(request.field("cursor").text()).value_or(-1) : 0;
        if ( offset < 0 || offset > 1000000) return protocol::error("invalid_cursor");
        const auto pattern = iiFileProvider::fsio::path(absolute + "/*").make_preferred();
        WIN32_FIND_DATAW entry{}; const auto search = FindFirstFileW(pattern.c_str(), &entry);
        if (search == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND
            ? ii::json::Object{{"ok", true}, {"entries", ii::json::Array{}}, {"nextCursor", ""}}
            : protocol::error("list_failed");
        struct Search { HANDLE value; ~Search() { FindClose(value); } } close{search};
        ii::json::Array entries; std::int64_t index = 0; bool more = false;
        do {
            const auto name = iiFileProvider::fsio::text(std::filesystem::path(entry.cFileName));
            if (!safeEntry(name) || (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            if (index++ < offset) continue;
            if (entries.size() == 256) { more = true; break; }
            const bool directory = entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
            auto child = open(iiFileProvider::fsio::text(iiFileProvider::fsio::path(absolute)/iiFileProvider::fsio::path(name)), FILE_READ_ATTRIBUTES, directory);
            BY_HANDLE_FILE_INFORMATION info{};
            if (!child || !GetFileInformationByHandle(child->value, &info)) continue;
            entries.push_back(ii::json::Object{{"name", name}, {"directory", directory},
                {"size", std::to_string((std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow)}, {"version", version(info)}});
        } while (FindNextFileW(search, &entry));
        return {{"ok", true}, {"entries", entries}, {"nextCursor", more ? std::to_string(offset + entries.size()) : std::string()}};
    }
    if (op == "read" || op == "stat") {
        auto file = open(absolute, GENERIC_READ, false); BY_HANDLE_FILE_INFORMATION info{};
        if (!file || !GetFileInformationByHandle(file->value, &info)) return protocol::error("not_file");
        const auto revision = version(info);
        const auto size = (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        if (request.contains("version") && request.field("version").text() != revision) return protocol::error("file_changed");
        if (op == "stat") return {{"ok", true}, {"size", std::to_string(size)}, {"version", revision}};
        const auto offset = request.contains("offset") ?
            ii::core::parse_integer<std::int64_t>(request.field("offset").text()).value_or(-1) : 0;
        if ( offset < 0 || std::uint64_t(offset) > size) return protocol::error("invalid_offset");
        LARGE_INTEGER position{}; position.QuadPart = offset;
        if (!SetFilePointerEx(file->value, position, nullptr, FILE_BEGIN)) return protocol::error("read_failed");
        std::string bytes(std::min<std::uint64_t>(FileShare::ChunkBytes, size - offset), '\0'); DWORD count = 0;
        if (!ReadFile(file->value, bytes.data(), DWORD(bytes.size()), &count, nullptr)) return protocol::error("read_failed");
        bytes.resize(count);
        return {{"ok", true}, {"data", std::string(ii::core::encode_base64(bytes))}, {"offset", std::to_string(offset)},
            {"size", std::to_string(size)}, {"version", revision}, {"eof", std::uint64_t(offset) + count == size}};
    }
    const auto native = iiFileProvider::fsio::path(absolute).make_preferred();
    const auto destination = native.c_str();
    if (path.empty()) return protocol::error("invalid_path");
    if (op == "mkdir") return iiFileProvider::native::createDirectoryWindows(destination, nullptr)
        ? ii::json::Object{{"ok", true}} : protocol::error("create_failed_or_exists");
    if (op == "write") {
        const auto encoded = request.field("data").text();
        if (encoded.size() > ((FileShare::ChunkBytes + 2) / 3) * 4) return protocol::error("write_too_large");
        const auto decoded = ii::core::decode_base64(encoded);
        if (!request.field("data").is_text() || !decoded || decoded->size() > FileShare::ChunkBytes) return protocol::error("invalid_data");
        const auto temporary = (iiFileProvider::fsio::path(pinned.absolute)/(".iiwebserver-"+protocol::uuid())).make_preferred();
        const auto source = temporary.c_str();
        const auto file = iiFileProvider::native::createFile(source, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return protocol::error("write_failed");
        DWORD written = 0;
        const bool stored = WriteFile(file, decoded->data(), DWORD(decoded->size()), &written, nullptr)
            && written == DWORD(decoded->size()) && FlushFileBuffers(file);
        const bool published = stored && CreateHardLinkW(destination, source, nullptr);
        CloseHandle(file); DeleteFileW(source);
        if (published) iiFileProvider::native::Presentation::enqueue(iiFileProvider::fsio::path(absolute));
        return published ? ii::json::Object{{"ok", true}, {"size", std::to_string(written)}} : protocol::error("write_failed_or_exists");
    }
    return protocol::error("unsupported_operation");
}
}
#endif
