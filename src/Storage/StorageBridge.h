#pragma once
#include <iiJson/Document.h>
#include <string>
#include <cstdint>

#include <iiSDKCore/Runtime/Callbacks.h>


#include "iiWebServerExport.h"
#include "NetworkTypes.h"
#include <memory>

namespace iiWebServer {

struct StorageBridgeOptions {
    std::string executable; // Absolute rclone executable; empty = discover on PATH.
    std::string configFile; // Explicit, owner-only configuration. Empty = no configured remotes.
    std::string configPassword; // For an encrypted rclone config, child environment only.
    std::string runtimeDirectory; // Existing private directory for cache/temp data, outside exported roots.
    std::string ftpPythonExecutable; // Optional Python with pyftpdlib + pyOpenSSL for fully protected FTPS/FTPES.
    std::string ftpServerScript; // Installed share/iiWebServer/ftp_server.py (explicit trusted path).
};

enum class StorageOperation { Providers, List, Stat, CopyFile, CopyDirectory, MakeDirectory, RemoveFile, Check };
struct StorageRequest {
    StorageOperation operation = StorageOperation::List;
    std::string source; // Absolute local path or a named remote:path from the explicit config.
    std::string destination;
    bool overwrite = false;
    int timeoutMs = 300000;
};
struct StorageResult {
    bool ok = false;
    bool cancelled = false;
    int exitCode = -1;
    std::string error; // Stable code; never the backend's credential-bearing diagnostic text.
    ii::json::Item data; // Provider catalogue, directory listing, or stat result.
};

/// Noninteractive access to every backend compiled into the selected rclone.
/// Four concurrent jobs, explicit config, no shell and no inherited RCLONE_* settings.
class IIWEBSERVER_EXPORT StorageBridge final {
public:
    ii::runtime::CallbackScope callbacks;
    explicit StorageBridge(StorageBridgeOptions options, ii::runtime::EventLoop& events);
    ~StorageBridge();
    std::string start(const StorageRequest &request);
    void cancel(const std::string &id);
    ii::runtime::Event<std::string, iiWebServer::StorageResult> finished;
private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

enum class FileServerProtocol { Http, Https, WebDav, WebDavs, Ftp, Ftps, FtpES, Sftp, S3, S3Tls, Restic, ResticTls, Nfs };
struct FileServerOptions {
    FileServerProtocol protocol = FileServerProtocol::WebDavs;
    std::string root; // Absolute existing directory, or configured remote:path.
    Address address = Address::loopback();
    std::uint16_t port = 0; // Required, explicit port.
    std::string username; // S3: access key ID. Other authenticated servers: account-scoped service user.
    std::string password; // S3: secret key. Child environment, never command-line arguments.
    std::string certificate;
    std::string privateKey; // TLS key, or persistent SSH host key for SFTP.
    std::string authorizedKeys; // Optional SFTP client public keys.
    bool readOnly = true;
    bool allowCleartext = false; // Required for plain protocols on non-loopback interfaces.
    std::string passivePorts = "30000-32000"; // FTP data ports; configure firewall/NAT separately.
    std::string publicAddress; // Optional FTP passive-mode advertised IP.
};

/// Managed standard-protocol host. Auth is explicit and independent of Society account sessions.
/// Each object owns one child; stop/destruction terminates it. Backend failure is reported, not restarted silently.
class IIWEBSERVER_EXPORT FileProtocolServer final {
public:
    ii::runtime::CallbackScope callbacks;
    explicit FileProtocolServer(StorageBridgeOptions backend, ii::runtime::EventLoop& events);
    ~FileProtocolServer();
    bool start(const FileServerOptions &options);
    void stop();
    bool isRunning() const;
    std::string errorString() const;
    ii::runtime::Event<> started; // Child launched; protocol readiness/authentication must be checked by the client.
    ii::runtime::Event<> stopped;
    ii::runtime::Event<std::string> failed;
private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace iiWebServer
