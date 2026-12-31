#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>

#include <iiSDKCore/Runtime/Callbacks.h>


#include "iiWebServerExport.h"
#include "NetworkTypes.h"
#include <functional>
#include <memory>

namespace iiWebServer {

struct IIWEBSERVER_EXPORT Principal {
    std::string accountId;
    std::int64_t expiresAt{}; // Unix milliseconds, zero if not authenticated.
};
// Invoke completions on the relay owner thread. Only the first result for
// this verification is consumed, including an exception before delivery.
using AuthCompletion = std::function<void(Principal)>;
// The trusted authority derives accountId from a credential, never from client JSON.
using Authenticator = std::function<void(const std::string &, AuthCompletion)>;
// A device-bound verifier derives both values from the credential authority;
// peer IDs supplied over the socket are never accepted as proof of identity.
struct IIWEBSERVER_EXPORT DevicePrincipal {
    Principal account;
    std::string deviceId;
};
using DeviceAuthCompletion = std::function<void(DevicePrincipal)>;
using DeviceAuthenticator = std::function<void(const std::string &, DeviceAuthCompletion)>;
using RequestHandler = std::function<ii::json::Object(const std::string &peerId, const ii::json::Object &)>;

class IIWEBSERVER_EXPORT SessionAuthenticator final {
public:
    ii::runtime::CallbackScope callbacks;
    explicit SessionAuthenticator(std::string sessionUrl, ii::runtime::EventLoop& events);
    ~SessionAuthenticator();
    void authenticate(const std::string &cookie, AuthCompletion completion);
    // Request a native-app session from the trusted authority and return only
    // its verified account and device. Cookies are not persisted or redirected.
    void authenticateDevice(const std::string &cookie, DeviceAuthCompletion completion);
private:
    class Private;
    std::unique_ptr<Private> d;
};

class IIWEBSERVER_EXPORT RelayServer final {
public:
    ii::runtime::CallbackScope callbacks;
    enum DeviceBinding { DeviceBound };
    explicit RelayServer(Authenticator authenticate, ii::runtime::EventLoop& events);
    // Device-bound relays reject registration and reauthentication if a
    // verified account session names another device. Legacy account-only relays
    // remain available to other consumers through the existing constructor.
    RelayServer(DeviceAuthenticator authenticate, DeviceBinding, ii::runtime::EventLoop& events);
    ~RelayServer();
    /// Remaining time to the next one-shot protocol deadline. No deadline
    /// means no scheduled expiry work, independently of socket readiness.
    [[nodiscard]] std::optional<std::chrono::milliseconds> nextDeadline() const;
    [[nodiscard]] bool heartbeatScheduled() const;
    // Plaintext is accepted only when bound to a literal loopback address.
    bool listen(const Address &address, std::uint16_t port = 0,
                const TlsConfiguration &tls = {});
    void stop();
    std::uint16_t port() const;
    std::string errorString() const;
private:
    class Private;
    std::unique_ptr<Private> d;
};

struct IIWEBSERVER_EXPORT PeerOptions {
    std::string relayUrl;
    std::string credential; // Cookie header for the trusted account authority; memory only.
    std::string peerId;
    std::string name;
    std::string service = std::string("files");
    ii::json::Object metadata;
    bool hostFiles = true;
    bool localEnabled = true;
    bool localHostingEnabled = true;
    Address listenAddress = Address::any();
    std::uint16_t localPort = 0;
    TlsConfiguration localTls;
    TlsConfiguration relayTls = {};
    std::vector<std::string> localAddresses; // Empty: enumerate active, non-loopback IPv4 interfaces.
    int localTimeoutMs = 1200;
    // Overall request deadline, including connection setup and relay transit.
    // A relay receives the remaining bounded lifetime; older relays can still
    // apply their legacy shorter timeout.
    int requestTimeoutMs = 60000;
};

// A consuming app can host and browse with the same Peer. All callbacks run on
// its dispatch thread. Local TLS is pinned to the authenticated account directory.
class IIWEBSERVER_EXPORT Peer final {
public:
    ii::runtime::CallbackScope callbacks;
    explicit Peer(ii::runtime::EventLoop& events);
    ~Peer();
    /// Remaining time to the next one-shot protocol deadline. No deadline
    /// means no scheduled expiry work, independently of socket readiness.
    [[nodiscard]] std::optional<std::chrono::milliseconds> nextDeadline() const;
    // Set while stopped. Managed account clients fail closed unless the relay
    // confirms that this exact device was verified by the account authority.
    // A synchronous change during start supersedes that start; repeating the
    // same policy does not. The peer and its callbacks remain on its dispatch thread.
    bool requireDeviceBinding(bool required);
    bool start(const PeerOptions &options, RequestHandler handler = {});
    void stop();
    bool isReady() const;
    ii::json::Array peers() const;
    std::string accountId() const;
    std::string errorString() const;
    std::uint16_t localPort() const;
    void refreshPeers();
    // Request completion is asynchronous, including validation errors. A request
    // sent to a host is never replayed automatically across transports.
    std::string request(const std::string &peerId, const ii::json::Object &payload);
    // A QR offer is single-use and bound to the live host/account/service.
    std::string createPairingOffer();
    std::string claimPairingOffer(const std::string &code, const std::string &expectedHost);
    void confirmPairing(const std::string &pairingId);
    void cancelPairing(const std::string &requestId);
    ii::runtime::Event<> stateChanged;
    ii::runtime::Event<> peersChanged;
    ii::runtime::Event<std::string, ii::json::Object, std::string> completed;
    ii::runtime::Event<ii::json::Object> pairingEvent;
private:
    class Private;
    std::unique_ptr<Private> d;
};

// Ordinary filesystem share. Root and every component are checked on each call.
// An optional application guard can additionally pin a container UUID/layout.
class IIWEBSERVER_EXPORT FileShare {
public:
    explicit FileShare(std::string root, std::function<bool()> guard = {});
    ii::json::Object handle(const ii::json::Object &request) const;
    static constexpr std::int64_t ChunkBytes = 256 * 1024;
private:
    std::string resolve(const std::string &relative, bool allowMissing = false) const;
    std::string m_root;
    std::function<bool()> m_guard;
    std::uint64_t m_device = 0, m_inode = 0;
};

} // namespace iiWebServer
