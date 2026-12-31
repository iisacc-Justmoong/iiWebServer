#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <format>
#include "../Hosting/RootPath.h"
#include <iiFileProviderStorage.h>
#include <iiFileProviderPresentation.h>
#include "WebServer.h"
#include "Protocol.h"
#include "WindowsFileShare.h"
#if defined(__unix__) || defined(__APPLE__)
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace iiWebServer {
namespace {
bool relative(const std::string &path) {
    if (!ii::core::valid_utf8(path) || ii::core::utf16_units(path)>4096 || path.starts_with('/') || path.contains('\\') || path.contains(':') || path.contains('\0')) return false;
    if (path.empty()) return true;
    for (const auto &part : ii::core::split_fields(path, '/'))
        if (part.empty() || part == "." || part == ".." || part.starts_with(".iiwebserver-")
            || iiFileProvider::native::Presentation::isControlFile(iiFileProvider::fsio::path(part))) return false;
    return true;
}
#if defined(__unix__) || defined(__APPLE__)
struct Fd {
    int value = -1;
    explicit Fd(int fd = -1) : value(fd) {}
    ~Fd() { if (value >= 0) ::close(value); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
};
int confined(const std::string &root, const std::string &path, std::uint64_t device, std::uint64_t inode, bool directory) {
    int fd = iiFileProvider::native::openFile(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat stat{};
    if (::fstat(fd, &stat) != 0 || std::uint64_t(stat.st_dev) != device || std::uint64_t(stat.st_ino) != inode) { ::close(fd); return -1; }
    const auto parts = path.empty() ? std::vector<std::string>() : ii::core::split_fields(path, '/');
    for (std::ptrdiff_t i = 0; i < parts.size(); ++i) {
        const int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | ((directory || i + 1 < parts.size()) ? O_DIRECTORY : 0);
        const int next = iiFileProvider::native::openFileAt(fd, parts[i].c_str(), flags);
        ::close(fd); fd = next; if (fd < 0) return -1;
    }
    return fd;
}
std::string version(const struct stat &s) {
#ifdef __APPLE__
    const auto time = s.st_mtimespec;
#else
    const auto time = s.st_mtim;
#endif
    return std::format("{}:{}:{}:{}:{}", std::uint64_t(s.st_dev), std::uint64_t(s.st_ino), s.st_size, time.tv_sec, time.tv_nsec);
}
#endif
}
FileShare::FileShare(std::string root, std::function<bool()> guard) : m_guard(std::move(guard)) {
    std::error_code ec;
    if (detail::absoluteRoot(root)) {
        const auto selected = iiFileProvider::fsio::path(root);
        const auto resolved = std::filesystem::canonical(selected, ec);
        if (!ec && resolved == selected && iiFileProvider::fsio::ordinary(selected,true)) m_root = root;
    }
#if defined(__unix__) || defined(__APPLE__)
    struct stat s{};
    if (!m_root.empty() && ::lstat(m_root.c_str(), &s) == 0) { m_device = s.st_dev; m_inode = s.st_ino; }
#elif defined(_WIN32)
    const auto rootHandle = windows_files::open(m_root, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, true);
    BY_HANDLE_FILE_INFORMATION nativeInfo{};
    if (rootHandle && GetFileInformationByHandle(rootHandle->value, &nativeInfo)) {
        m_device = nativeInfo.dwVolumeSerialNumber; m_inode = windows_files::id(nativeInfo);
    } else m_root.clear();
#endif
}
std::string FileShare::resolve(const std::string &path, bool allowMissing) const {
    if (m_root.empty() || !relative(path) || (m_guard && !m_guard())) return {};
    const auto root = iiFileProvider::fsio::path(m_root);
    std::error_code ec;
    if (std::filesystem::canonical(root,ec) != root || ec) return {};
    auto current = root;
    if (!path.empty()) {
        const auto parts = ii::core::split_fields(path,'/');
        for (std::size_t i=0;i<parts.size();++i) {
            current /= iiFileProvider::fsio::path(parts[i]);
            const auto status = std::filesystem::symlink_status(current,ec);
            if (allowMissing && i+1==parts.size() && status.type()==std::filesystem::file_type::not_found) break;
            if (ec || std::filesystem::is_symlink(status) ||
                std::filesystem::canonical(current,ec) != current || ec) return {};
        }
    }
    return iiFileProvider::fsio::text(current);
}
ii::json::Object FileShare::handle(const ii::json::Object &request) const {
    const auto op = request.field("op").text(), path = request.field("path").text();
    if (request.contains("path") && !request.field("path").is_text()) return protocol::error("invalid_path");
    const auto absolute = resolve(path, op == "write" || op == "mkdir");
    if (absolute.empty()) return protocol::error("invalid_or_unavailable_path");
#if defined(__unix__) || defined(__APPLE__)
    if (op == "list") {
        const auto offset = request.contains("cursor") ?
            ii::core::parse_integer<std::int64_t>(request.field("cursor").text()).value_or(-1) : 0;
        if ( offset < 0 || offset > 1000000) return protocol::error("invalid_cursor");
        const int fd = confined(m_root, path, m_device, m_inode, true); if (fd < 0) return protocol::error("not_directory");
        DIR *directory = ::fdopendir(fd); if (!directory) { ::close(fd); return protocol::error("not_directory"); }
        ii::json::Array entries; std::int64_t index = 0; bool more = false;
        while (const auto *entry = ::readdir(directory)) {
            const std::string name(entry->d_name); const auto text = name;
            if (name == "." || name == ".." || !relative(text)) continue;
            struct stat s{};
            if (::fstatat(fd, name.data(), &s, AT_SYMLINK_NOFOLLOW) != 0 || (!S_ISREG(s.st_mode) && !S_ISDIR(s.st_mode))) continue;
            if (index++ < offset) continue;
            if (entries.size() == 256) { more = true; break; }
            entries.push_back(ii::json::Object{{"name", text}, {"directory", S_ISDIR(s.st_mode)}, {"size", std::to_string(s.st_size)}, {"version", version(s)}});
        }
        ::closedir(directory);
        return {{"ok", true}, {"entries", entries}, {"nextCursor", more ? std::to_string(offset + entries.size()) : std::string()}};
    }
    if (op == "read" || op == "stat") {
        Fd fd(confined(m_root, path, m_device, m_inode, false)); struct stat s{};
        if (fd.value < 0 || ::fstat(fd.value, &s) != 0 || !S_ISREG(s.st_mode)) return protocol::error("not_file");
        const auto revision = version(s);
        if (request.contains("version") && request.field("version").text() != revision) return protocol::error("file_changed");
        if (op == "stat") return {{"ok", true}, {"size", std::to_string(s.st_size)}, {"version", revision}};
        const auto offset = request.contains("offset") ?
            ii::core::parse_integer<std::int64_t>(request.field("offset").text()).value_or(-1) : 0;
        if ( offset < 0 || offset > s.st_size) return protocol::error("invalid_offset");
        std::string bytes(std::min<std::int64_t>(ChunkBytes, s.st_size - offset), '\0');
        const auto count = ::pread(fd.value, bytes.data(), size_t(bytes.size()), offset);
        struct stat after{};
        if (count < 0 || ::fstat(fd.value, &after) != 0) return protocol::error("read_failed");
        if (version(after) != revision) return protocol::error("file_changed");
        bytes.resize(count);
        return {{"ok", true}, {"data", std::string(ii::core::encode_base64(bytes))}, {"offset", std::to_string(offset)},
            {"size", std::to_string(s.st_size)}, {"version", revision}, {"eof", offset + count == s.st_size}};
    }
    if (op == "write" || op == "mkdir") {
        if (path.empty()) return protocol::error("invalid_path");
        const auto parent = path.contains('/') ? path.substr(0,path.rfind('/')) : std::string();
        const auto name = path.substr(path.rfind('/')+1);
        Fd directory(confined(m_root, parent, m_device, m_inode, true));
        if (directory.value < 0) return protocol::error("not_directory");
        if (op == "mkdir") return iiFileProvider::native::makeDirectoryAt(directory.value, name.data(), 0700) == 0 ? ii::json::Object{{"ok", true}} : protocol::error("create_failed_or_exists");
        const auto encoded = request.field("data").text();
        if (encoded.size() > ((ChunkBytes + 2) / 3) * 4) return protocol::error("write_too_large");
        const auto decoded = ii::core::decode_base64(encoded);
        if (!request.field("data").is_text() || !decoded || decoded->size() > ChunkBytes) return protocol::error("invalid_data");
        const auto temporary = std::string(".iiwebserver-") + protocol::uuid();
        Fd fd(iiFileProvider::native::openFileAt(directory.value, temporary.data(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (fd.value < 0) return protocol::error("write_failed");
        std::int64_t written = 0;
        while (written < decoded->size()) {
            const auto count = ::write(fd.value, decoded->data() + written, size_t(decoded->size() - written));
            if (count <= 0) break; written += count;
        }
        const bool ok = written == decoded->size() && ::fsync(fd.value) == 0
            && ::linkat(directory.value, temporary.data(), directory.value, name.data(), 0) == 0;
        ::unlinkat(directory.value, temporary.data(), 0);
        if (ok) iiFileProvider::native::Presentation::enqueue(iiFileProvider::fsio::path(absolute));
        return ok ? ii::json::Object{{"ok", true}, {"size", std::to_string(written)}} : protocol::error("write_failed_or_exists");
    }
#elif defined(_WIN32)
    return windows_files::handle(m_root, m_device, m_inode, request);
#else
    // Until native no-follow handles are implemented, fail closed on platforms
    // without descriptor-relative confinement during a concurrent rename.
    (void)(op);
    return protocol::error("filesystem_hosting_unsupported_platform");
#endif
    return protocol::error("unsupported_operation");
}
}
