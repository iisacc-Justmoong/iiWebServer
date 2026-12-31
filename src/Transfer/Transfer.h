#pragma once
#include <string>
#include <vector>
#include <cstdint>

#include <iiSDKCore/Runtime/Callbacks.h>


#include "iiWebServerExport.h"
#include <memory>

namespace iiWebServer {

enum class TransferOperation { Download, Upload, List };

struct TransferProtocol {
    std::string scheme;
    bool download = false;
    bool upload = false;
    bool list = false;
    bool encrypted = false;
};

struct TransferRequest {
    std::string url;
    TransferOperation operation = TransferOperation::Download;
    std::string localPath; // Download/list output or upload input. Binary, no extension restrictions.
    std::string username;
    std::string password;
    std::string bearerToken;
    std::string caFile;
    std::string clientCertificate;
    std::string clientKey;
    std::string sshKnownHosts; // Required for SFTP/SCP; unknown/changed host keys fail.
    std::string sshPrivateKey;
    std::string sshPublicKey;
    std::string keyPassword;
    std::string awsSigV4; // e.g. aws:amz:us-east-1:s3, with username/password as access/secret keys.
    std::string httpVersion; // Empty = automatic; "1.0", "1.1", "2", "3". HTTP/2 and /3 permit fallback.
    bool allowCleartext = false; // Plain protocols are otherwise limited to literal loopback.
    std::int64_t maximumBytes = 0; // 0 = unlimited, streamed rather than buffered in memory.
    std::string expectedSha256; // Optional 64 hex characters. Failed downloads preserve the old file.
    int connectTimeoutMs = 10000;
    int timeoutMs = 300000;
};

struct TransferResult {
    bool ok = false;
    bool cancelled = false;
    std::string error; // Stable error code; contains no URL, credentials, server body or curl diagnostics.
    std::string protocol;
    std::int64_t bytes = 0;
    std::string sha256;
    int responseCode = 0;
    std::string httpVersion; // Actually negotiated HTTP version, empty for non-HTTP transfers.
};

/// Owner-thread API; each transfer runs independently of the host event loop.
/// Up to four active transfers; every start returns an ID and completes asynchronously once.
class IIWEBSERVER_EXPORT FileTransfer final {
public:
    ii::runtime::CallbackScope callbacks;
    explicit FileTransfer(ii::runtime::EventLoop& events);
    ~FileTransfer();
    static std::vector<TransferProtocol> protocols(); // Intersection with the linked libcurl's capabilities.
    static std::string backendVersion(); // Empty when built without libcurl.
    static std::vector<std::string> httpVersions();
    std::string start(const TransferRequest &request);
    void cancel(const std::string &id);
    int activeCount() const;
    // Owner-thread diagnostic. One count per interrupted direct delivery,
    // without retaining request data or writing to an application-owned log.
    [[nodiscard]] std::uint64_t callbackFailureCount() const noexcept;
    ii::runtime::Event<std::string, std::int64_t, std::int64_t> progress;
    ii::runtime::Event<std::string, iiWebServer::TransferResult> finished;
private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace iiWebServer
