#pragma once
#include <string>
#include <cstdint>

#include <iiSDKCore/Runtime/Callbacks.h>

#include "NetworkTypes.h"
#include <memory>

namespace iiWebServer {
// Owner-thread connection events. All wire, socket and TLS work belongs to iiNetwork.
class IIWEBSERVER_EXPORT WebSocket final {
public:
    ii::runtime::CallbackScope callbacks;
    explicit WebSocket(ii::runtime::EventLoop& events);
    ~WebSocket();
    void open(const std::string &);
    void abort();
    void close(std::uint16_t code = 1000, const std::string &reason = {});
    std::int64_t sendTextMessage(const std::string &);
    std::int64_t sendBinaryMessage(const std::string &);
    void ping();
    ii::network::SocketState state() const;
    std::int64_t bytesToWrite() const;
    std::string errorString() const;
    std::string peerAddress() const;
    std::string peerCertificateFingerprint() const;
    void setTlsConfiguration(TlsConfiguration);
    // Negotiated only after the authenticated peer advertises binary framing.
    bool binaryFrames = false;
    void detachReceiver(const ii::runtime::CallbackScope& receiver);
    ii::runtime::Event<> connected;
    ii::runtime::Event<> disconnected;
    ii::runtime::Event<> errorOccurred;
    ii::runtime::Event<std::string> textMessageReceived;
    ii::runtime::Event<std::string> binaryMessageReceived;
private:
    friend class WebSocketServer;
    struct Private;
    std::shared_ptr<Private> d;
};
class IIWEBSERVER_EXPORT WebSocketServer final {
public:
    ii::runtime::CallbackScope callbacks;
    explicit WebSocketServer(ii::runtime::EventLoop& events);
    ~WebSocketServer();
    bool listen(const Address &, std::uint16_t, const TlsConfiguration &);
    std::uint16_t serverPort() const;
    bool hasPendingConnections() const;
    std::unique_ptr<WebSocket> nextPendingConnection();
    std::string errorString() const;
    ii::runtime::Event<> newConnection;
private:
    struct Private;
    std::unique_ptr<Private> d;
};
}
