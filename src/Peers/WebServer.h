#pragma once

#include "iiWebServerExport.h"
#include <QDateTime>
#include "NetworkTypes.h"
#include <QJsonObject>
#include <QJsonArray>
#include <QObject>
#include <QUrl>
#include <functional>
#include <memory>

namespace iiWebServer {

struct IIWEBSERVER_EXPORT Principal {
    QString accountId;
    QDateTime expiresAt;
};
// Invoke completions on the relay owner thread. Only the first result for
// this verification is consumed, including an exception before delivery.
using AuthCompletion = std::function<void(Principal)>;
// The trusted authority derives accountId from a credential, never from client JSON.
using Authenticator = std::function<void(const QByteArray &, AuthCompletion)>;
// A device-bound verifier derives both values from the credential authority;
// peer IDs supplied over the socket are never accepted as proof of identity.
struct IIWEBSERVER_EXPORT DevicePrincipal {
    Principal account;
    QString deviceId;
};
using DeviceAuthCompletion = std::function<void(DevicePrincipal)>;
using DeviceAuthenticator = std::function<void(const QByteArray &, DeviceAuthCompletion)>;
using RequestHandler = std::function<QJsonObject(const QString &peerId, const QJsonObject &)>;

class IIWEBSERVER_EXPORT SessionAuthenticator final : public QObject {
    Q_OBJECT
public:
    explicit SessionAuthenticator(QUrl sessionUrl, QObject *parent = nullptr);
    ~SessionAuthenticator() override;
    void authenticate(const QByteArray &cookie, AuthCompletion completion);
    // Request a native-app session from the trusted authority and return only
    // its verified account and device. Cookies are not persisted or redirected.
    void authenticateDevice(const QByteArray &cookie, DeviceAuthCompletion completion);
private:
    class Private;
    std::unique_ptr<Private> d;
};

class IIWEBSERVER_EXPORT RelayServer final : public QObject {
    Q_OBJECT
public:
    enum DeviceBinding { DeviceBound };
    explicit RelayServer(Authenticator authenticate, QObject *parent = nullptr);
    // Device-bound relays reject registration and reauthentication if a
    // verified account session names another device. Legacy account-only relays
    // remain available to other consumers through the existing constructor.
    RelayServer(DeviceAuthenticator authenticate, DeviceBinding, QObject *parent = nullptr);
    ~RelayServer() override;
    // Plaintext is accepted only when bound to a literal loopback address.
    bool listen(const Address &address, quint16 port = 0,
                const TlsConfiguration &tls = {});
    void stop();
    quint16 port() const;
    QString errorString() const;
private:
    class Private;
    std::unique_ptr<Private> d;
};

struct IIWEBSERVER_EXPORT PeerOptions {
    QUrl relayUrl;
    QByteArray credential; // Cookie header for the trusted account authority; memory only.
    QString peerId;
    QString name;
    QString service = QStringLiteral("files");
    QJsonObject metadata;
    bool hostFiles = true;
    bool localEnabled = true;
    bool localHostingEnabled = true;
    Address listenAddress = Address::any();
    quint16 localPort = 0;
    TlsConfiguration localTls;
    TlsConfiguration relayTls = {};
    QStringList localAddresses; // Empty: enumerate active, non-loopback IPv4 interfaces.
    int localTimeoutMs = 1200;
    // Overall request deadline, including connection setup and relay transit.
    // A relay receives the remaining bounded lifetime; older relays can still
    // apply their legacy shorter timeout.
    int requestTimeoutMs = 60000;
};

// A consuming app can host and browse with the same Peer. All callbacks run on
// its Qt thread. Local TLS is pinned to the authenticated account directory.
class IIWEBSERVER_EXPORT Peer final : public QObject {
    Q_OBJECT
public:
    explicit Peer(QObject *parent = nullptr);
    ~Peer() override;
    // Set while stopped. Managed account clients fail closed unless the relay
    // confirms that this exact device was verified by the account authority.
    // A synchronous change during start supersedes that start; repeating the
    // same policy does not. The peer and its callbacks remain on its Qt thread.
    bool requireDeviceBinding(bool required);
    bool start(const PeerOptions &options, RequestHandler handler = {});
    void stop();
    bool isReady() const;
    QJsonArray peers() const;
    QString accountId() const;
    QString errorString() const;
    quint16 localPort() const;
    void refreshPeers();
    // Request completion is asynchronous, including validation errors. A request
    // sent to a host is never replayed automatically across transports.
    QString request(const QString &peerId, const QJsonObject &payload);
    // A QR offer is single-use and bound to the live host/account/service.
    QString createPairingOffer();
    QString claimPairingOffer(const QString &code, const QString &expectedHost);
    void confirmPairing(const QString &pairingId);
    void cancelPairing(const QString &requestId);
signals:
    void stateChanged();
    void peersChanged();
    void completed(QString requestId, QJsonObject result, QString transport);
    void pairingEvent(QJsonObject event);
private:
    class Private;
    std::unique_ptr<Private> d;
};

// Ordinary filesystem share. Root and every component are checked on each call.
// An optional application guard can additionally pin a container UUID/layout.
class IIWEBSERVER_EXPORT FileShare {
public:
    explicit FileShare(QString root, std::function<bool()> guard = {});
    QJsonObject handle(const QJsonObject &request) const;
    static constexpr qint64 ChunkBytes = 256 * 1024;
private:
    QString resolve(const QString &relative, bool allowMissing = false) const;
    QString m_root;
    std::function<bool()> m_guard;
    quint64 m_device = 0, m_inode = 0;
};

} // namespace iiWebServer
