#pragma once
#include <iiJson/Document.h>
#include <string>
#include <vector>
#include <cstdint>

#include <iiSDKCore/Runtime/Callbacks.h>

#include "WebServer.h"

namespace iiWebServer {
// A local-only, untrusted QR payload. It contains no account credential.
struct IIWEBSERVER_EXPORT LanLink {
    std::vector<std::string> addresses;
    std::uint16_t port = 0;
    std::string hostId, name, fingerprint, code;
    std::int64_t expiresAt{}; // Unix milliseconds, zero if not authenticated.
    std::string encode() const;
    static bool decode(const std::string &text, LanLink *result);
    static bool localAddress(const std::string &address);
};

class IIWEBSERVER_EXPORT LanPeer final {
public:
    ii::runtime::CallbackScope callbacks;
    explicit LanPeer(ii::runtime::EventLoop& events);
    ~LanPeer();
    /// Remaining time to the next one-shot protocol deadline. No deadline
    /// means no scheduled expiry work, independently of socket readiness.
    [[nodiscard]] std::optional<std::chrono::milliseconds> nextDeadline() const;
    // Desktop only. Empty addresses enumerate active Wi-Fi/Ethernet interfaces.
    bool startHost(std::string hostId, std::string name, RequestHandler handler,
                   std::vector<std::string> addresses = {}, Address bindAddress = Address::any());
    std::string createOffer(int lifetimeSeconds = 60);
    // Discovery offers bind a candidate and require a human comparison of the
    // TLS-bound code before the host exposes any Files metadata or bytes.
    std::string createDeviceOffer(const std::string &peerId, int lifetimeSeconds = 60);
    std::string verificationCode() const;
    bool confirmDevice();
    bool join(const std::string &qr, std::string peerId, std::string name);
    using PairingSigner = std::function<ii::json::Object(const std::string &)>;
    using PairingVerifier = std::function<bool(const std::string &, const ii::json::Object &)>;
    // Both callbacks are required when authentication is configured.
    void setPairingAuthentication(PairingSigner signer, PairingVerifier verifier);
    void cancelPairing();
    void stop();
    bool hosting() const;
    bool connected() const;
    bool binaryTransferEnabled() const;
    std::string phase() const;
    std::string errorString() const;
    std::string qrText() const;
    std::string peerName() const;
    int secondsRemaining() const;
    ii::json::Array peers() const;
    std::vector<std::string> pairedDeviceIds() const;
    std::string request(const std::string &host, const ii::json::Object &payload);
    ii::runtime::Event<> changed;
    ii::runtime::Event<std::string> paired;
    ii::runtime::Event<std::string, ii::json::Object, std::string> completed;
private:
    class Private;
    std::unique_ptr<Private> d;
};
}
