#include "VolumeProbe.h"

#include <QDir>
#include <QFile>
#include <limits>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#elif defined(Q_OS_WIN)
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
    result.error = QString::fromLatin1(code);
    return result;
}
bool matches(const VolumeRootIdentity &left, const VolumeRootIdentity &right)
{
    return left.device == right.device && left.file == right.file;
}
#ifdef Q_OS_UNIX
/// Local RAII owner for a read-only directory handle; it is never shared.
struct DirectoryHandle {
    int fd = -1;
    ~DirectoryHandle() { if (fd >= 0) ::close(fd); }
    DirectoryHandle(const DirectoryHandle &) = delete;
    DirectoryHandle &operator=(const DirectoryHandle &) = delete;
    explicit DirectoryHandle(int descriptor) : fd(descriptor) {}
};
#elif defined(Q_OS_WIN)
/// Local RAII owner for a handle opened without following the final reparse point.
struct DirectoryHandle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~DirectoryHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    DirectoryHandle(const DirectoryHandle &) = delete;
    DirectoryHandle &operator=(const DirectoryHandle &) = delete;
    explicit DirectoryHandle(HANDLE handle) : value(handle) {}
};
DirectoryHandle openDirectory(const QString &root)
{
    const auto native = QDir::toNativeSeparators(root);
    return DirectoryHandle(CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), FILE_READ_ATTRIBUTES,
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
    identity.file = (quint64(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return true;
}
#endif
} // namespace

VolumeProbeResult VolumeProbe::execute(const VolumeProbeRequest &request) const
{
    const auto &root = request.root;
    if (root.isEmpty() || root.size() > 4096 || !root.isValidUtf16() || root.contains(QChar::Null)
        || root.contains('\\') || !QDir::isAbsolutePath(root) || QDir::cleanPath(root) != root)
        return failed("invalid_root");
#ifdef Q_OS_UNIX
    DirectoryHandle handle(::open(QFile::encodeName(root).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    if (handle.fd < 0 || ::fstat(handle.fd, &info) != 0 || !S_ISDIR(info.st_mode)) return failed("root_unavailable");
    VolumeRootIdentity identity{quint64(info.st_dev), quint64(info.st_ino)};
    if (request.expected && !matches(*request.expected, identity)) return failed("root_changed");
    struct statvfs capacity{};
    if (::fstatvfs(handle.fd, &capacity) != 0) return failed("capacity_unavailable");
    const auto blockSize = quint64(capacity.f_frsize ? capacity.f_frsize : capacity.f_bsize);
    const auto blocks = quint64(capacity.f_blocks);
    const auto available = quint64(capacity.f_bavail);
    if (!blockSize || blocks > std::numeric_limits<quint64>::max() / blockSize
        || available > blocks || available > std::numeric_limits<quint64>::max() / blockSize)
        return failed("capacity_unavailable");
    // Reopen by path after reading capacity so a concurrent root replacement
    // is not reported as an observation of the new root.
    DirectoryHandle after(::open(QFile::encodeName(root).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat verified{};
    if (after.fd < 0 || ::fstat(after.fd, &verified) != 0
        || !matches(identity, {quint64(verified.st_dev), quint64(verified.st_ino)})) return failed("root_changed");
    return {true, identity, blocks * blockSize, available * blockSize, {}};
#elif defined(Q_OS_WIN)
    auto handle = openDirectory(root);
    VolumeRootIdentity identity;
    if (!information(handle, identity)) return failed("root_unavailable");
    if (request.expected && !matches(*request.expected, identity)) return failed("root_changed");
    ULARGE_INTEGER available{}, total{};
    const auto native = QDir::toNativeSeparators(root);
    if (!GetDiskFreeSpaceExW(reinterpret_cast<LPCWSTR>(native.utf16()), &available, &total, nullptr))
        return failed("capacity_unavailable");
    // GetDiskFreeSpaceExW accepts paths, so verify the root again after its
    // observation to detect a concurrent replacement before publishing data.
    auto after = openDirectory(root);
    VolumeRootIdentity verified;
    if (!information(after, verified) || !matches(identity, verified)) return failed("root_changed");
    if (available.QuadPart > total.QuadPart) return failed("capacity_unavailable");
    return {true, identity, total.QuadPart, available.QuadPart, {}};
#else
    Q_UNUSED(request);
    return failed("unsupported_platform");
#endif
}
} // namespace iiWebServer
