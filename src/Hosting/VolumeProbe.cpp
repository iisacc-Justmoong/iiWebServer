#include <FileOperations.h>
#include <string>
#include <cstdint>
#include "RootPath.h"
#include "VolumeProbe.h"

#include <limits>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace iiWebServer {
namespace {
VolumeProbeResult failed(const char *code)
{
    VolumeProbeResult result;
    result.error = std::string(code);
    return result;
}
bool matches(const VolumeRootIdentity &left, const VolumeRootIdentity &right)
{
    return left.device == right.device && left.file == right.file;
}
#if defined(__unix__) || defined(__APPLE__)
/// Local RAII owner for a read-only directory handle; it is never shared.
struct DirectoryHandle {
    int fd = -1;
    ~DirectoryHandle() { if (fd >= 0) ::close(fd); }
    DirectoryHandle(const DirectoryHandle &) = delete;
    DirectoryHandle &operator=(const DirectoryHandle &) = delete;
    explicit DirectoryHandle(int descriptor) : fd(descriptor) {}
};
#elif defined(_WIN32)
/// Local RAII owner for a handle opened without following the final reparse point.
struct DirectoryHandle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~DirectoryHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    DirectoryHandle(const DirectoryHandle &) = delete;
    DirectoryHandle &operator=(const DirectoryHandle &) = delete;
    explicit DirectoryHandle(HANDLE handle) : value(handle) {}
};
DirectoryHandle openDirectory(const std::string &root)
{
    const auto native = iiFileProvider::fsio::path(root).make_preferred();
    return DirectoryHandle(CreateFileW(native.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
}
bool information(const DirectoryHandle &handle, VolumeRootIdentity &identity)
{
    BY_HANDLE_FILE_INFORMATION info{};
    if (handle.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle.value, &info)
        || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    identity.device = info.dwVolumeSerialNumber;
    identity.file = (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return true;
}
#endif
} // namespace

VolumeProbeResult VolumeProbe::execute(const VolumeProbeRequest &request) const
{
    const auto &root = request.root;
    if (!detail::absoluteRoot(root)) return failed("invalid_root");
#if defined(__unix__) || defined(__APPLE__)
    DirectoryHandle handle(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    if (handle.fd < 0 || ::fstat(handle.fd, &info) != 0 || !S_ISDIR(info.st_mode)) return failed("root_unavailable");
    VolumeRootIdentity identity{std::uint64_t(info.st_dev), std::uint64_t(info.st_ino)};
    if (request.expected && !matches(*request.expected, identity)) return failed("root_changed");
    struct statvfs capacity{};
    if (::fstatvfs(handle.fd, &capacity) != 0) return failed("capacity_unavailable");
    const auto blockSize = std::uint64_t(capacity.f_frsize ? capacity.f_frsize : capacity.f_bsize);
    const auto blocks = std::uint64_t(capacity.f_blocks);
    const auto available = std::uint64_t(capacity.f_bavail);
    if (!blockSize || blocks > std::numeric_limits<std::uint64_t>::max() / blockSize
        || available > blocks || available > std::numeric_limits<std::uint64_t>::max() / blockSize)
        return failed("capacity_unavailable");
    // Reopen by path after reading capacity so a concurrent root replacement
    // is not reported as an observation of the new root.
    DirectoryHandle after(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat verified{};
    if (after.fd < 0 || ::fstat(after.fd, &verified) != 0
        || !matches(identity, {std::uint64_t(verified.st_dev), std::uint64_t(verified.st_ino)})) return failed("root_changed");
    return {true, identity, blocks * blockSize, available * blockSize, {}};
#elif defined(_WIN32)
    auto handle = openDirectory(root);
    VolumeRootIdentity identity;
    if (!information(handle, identity)) return failed("root_unavailable");
    if (request.expected && !matches(*request.expected, identity)) return failed("root_changed");
    ULARGE_INTEGER available{}, total{};
    const auto native = iiFileProvider::fsio::path(root).make_preferred();
    if (!GetDiskFreeSpaceExW(native.c_str(), &available, &total, nullptr))
        return failed("capacity_unavailable");
    // GetDiskFreeSpaceExW accepts paths, so verify the root again after its
    // observation to detect a concurrent replacement before publishing data.
    auto after = openDirectory(root);
    VolumeRootIdentity verified;
    if (!information(after, verified) || !matches(identity, verified)) return failed("root_changed");
    if (available.QuadPart > total.QuadPart) return failed("capacity_unavailable");
    return {true, identity, total.QuadPart, available.QuadPart, {}};
#else
    (void)(request);
    return failed("unsupported_platform");
#endif
}
} // namespace iiWebServer
