#include "../Transport/Notification.h"
#include "LanPeer.h"
#include "Protocol.h"
#ifdef IIWEBSERVER_LAN_HOST
#include "LanIdentity.h"
#endif
#include <QCryptographicHash>
#include <QPointer>
#include <QRandomGenerator>
#include <QTimer>
#include <QTimeZone>
#include <QUrlQuery>
#include <algorithm>
#include <limits>

namespace iiWebServer {
using namespace protocol;
namespace {
bool hexToken(const QString &text) {
    static const QRegularExpression pattern("\\A[a-f0-9]{64}\\z");
    return pattern.match(text).hasMatch();
}
bool validLink(const LanLink &link) {
    if (link.addresses.isEmpty() || link.addresses.size() > 8 || !link.port || !identifier(link.hostId)
        || link.name.isEmpty() || link.name.size() > 128 || !hexToken(link.fingerprint) || !hexToken(link.code)
        || !link.expiresAt.isValid()) return false;
    for (const auto &address : link.addresses) if (!LanLink::localAddress(address)) return false;
    return true;
}
QString randomCode() {
    QByteArray bytes(32, Qt::Uninitialized);
    for (qsizetype i = 0; i < bytes.size(); i += 4) { const auto value = QRandomGenerator::system()->generate(); memcpy(bytes.data() + i, &value, 4); }
    return QString::fromLatin1(bytes.toHex());
}
QByteArray authenticationContext(const LanLink &link, const QString &peer, const QString &nonce) {
    return QJsonDocument(QJsonArray{link.hostId, peer, link.fingerprint, link.code, nonce}).toJson(QJsonDocument::Compact);
}
QString verification(const LanLink &link, const QString &peerId, const QString &nonce) {
    const auto digest = QCryptographicHash::hash((link.fingerprint + ':' + link.code + ':' + peerId + ':' + nonce).toUtf8(), QCryptographicHash::Sha256).toHex().left(12).toUpper();
    return QString::fromLatin1(digest.mid(0, 4) + '-' + digest.mid(4, 4) + '-' + digest.mid(8, 4));
}
bool sameCode(const QString &a, const QString &b) {
    const auto first = a.toLatin1(), second = b.toLatin1();
    if (first.size() != 64 || second.size() != 64) return false;
    unsigned diff = 0; for (int i = 0; i < 64; ++i) diff |= static_cast<unsigned char>(first[i] ^ second[i]);
    return diff == 0;
}
QStringList lanAddresses() {
    QStringList result;
    for (const auto &entry : ii::network::interfaces()) {
        const auto text = QString::fromStdString(entry.address);
        if (!entry.loopback && LanLink::localAddress(text) && !result.contains(text)) result.append(text);
    }
    return result.mid(0, 8);
}
}
bool LanLink::localAddress(const QString &text) {
    const auto address = Address::parse(text.toStdString());
    if (!address || address->family() != ii::network::AddressFamily::ipv4 || text.toStdString() != address->string()) return false;
    const auto &bytes = address->bytes();
    return address->is_loopback() || bytes[0] == 10 || (bytes[0] == 172 && bytes[1] >= 16 && bytes[1] <= 31)
        || (bytes[0] == 192 && bytes[1] == 168);
}
QString LanLink::encode() const {
    if (!validLink(*this)) return {};
    QUrl url("society://pair"); QUrlQuery query;
    query.addQueryItem("v", "2"); query.addQueryItem("addresses", addresses.join(','));
    query.addQueryItem("port", QString::number(port)); query.addQueryItem("host", hostId);
    query.addQueryItem("name", QString::fromLatin1(QUrl::toPercentEncoding(name)));
    query.addQueryItem("fingerprint", fingerprint); query.addQueryItem("code", code);
    query.addQueryItem("expires", QString::number(expiresAt.toMSecsSinceEpoch()));
    url.setQuery(query); return url.toString(QUrl::FullyEncoded);
}
bool LanLink::decode(const QString &text, LanLink *result) {
    if (!result || text.size() > 2048) return false;
    const QUrl url(text, QUrl::StrictMode); const QUrlQuery query(url);
    if (!url.isValid() || url.scheme() != "society" || url.host() != "pair" || !url.path().isEmpty()
        || !url.userInfo().isEmpty() || url.port() != -1 || url.hasFragment()) return false;
    QSet<QString> keys; const auto items = query.queryItems(); for (const auto &item : items) keys.insert(item.first);
    if (items.size() != 8 || keys != QSet<QString>{"v", "addresses", "port", "host", "name", "fingerprint", "code", "expires"}
        || query.queryItemValue("v") != "2") return false;
    const auto value = [&](const QString &key) { return query.queryItemValue(key, QUrl::FullyDecoded); };
    bool portOk, timeOk; LanLink link;
    link.addresses = value("addresses").split(','); link.port = value("port").toUShort(&portOk);
    link.hostId = value("host"); link.name = value("name"); link.fingerprint = value("fingerprint"); link.code = value("code");
    link.expiresAt = QDateTime::fromMSecsSinceEpoch(value("expires").toLongLong(&timeOk), QTimeZone::UTC);
    if (!portOk || !timeOk || !validLink(link)) return false;
    *result = link; return true;
}

class LanPeer::Private {
public:
    struct Session { QString id, name; bool paired = false; QDateTime deadline; bool awaitingApproval = false; bool binary = false; QByteArray authentication; };
    LanPeer *q;
    std::unique_ptr<WebSocketServer> server;
    QPointer<WebSocket> client;
    QHash<WebSocket *, Session> clients;
    QHash<QString, QDateTime> requests;
    // A handler may synchronously tear down its own connection. Keep just
    // the callable and its value arguments alive across the invocation.
    std::shared_ptr<const RequestHandler> handler;
    std::shared_ptr<const PairingSigner> signer;
    std::shared_ptr<const PairingVerifier> verifier;
    QByteArray authentication;
    bool authenticated = false;
    LanLink offer, joining;
    QString phase = "idle", error, qr, peerName, clientId, clientName, connectionError;
    QString expectedPeer, verificationCode, clientNonce;
    QTimer timer;
    QDateTime deadline, connectDeadline;
    int addressIndex = 0;
    bool clientPaired = false, helloSent = false, stopping = false, retiring = false;
    // A synchronous observer can replace a transport or pairing offer while
    // an older operation is notifying it. Track these independently: creating
    // an offer is a normal reaction to a host-start notification.
    quint64 lifecycleRevision = 0, pairingRevision = 0;
    // Every local provider failure belongs to this one request. Callback
    // exceptions do not supply a proof or authorize a pairing.
    QJsonObject handle(QString id, const QJsonObject &payload) const {
        const auto active = handler;
        try { if (active) return (*active)(id, payload); }
        catch (...) {}
        return protocol::error("host_error");
    }
    QJsonObject sign(const QByteArray &context) const {
        const auto active = signer;
        try { if (active) return (*active)(context); }
        catch (...) {}
        return {};
    }
    bool verify(const QByteArray &context, const QJsonObject &proof) const {
        const auto active = verifier;
        try { return active && (*active)(context, proof); }
        catch (...) { return false; }
    }
    explicit Private(LanPeer *owner) : q(owner) {
        timer.setParent(q); timer.setObjectName(QStringLiteral("LanPeer.deadline"));
        timer.setSingleShot(true); timer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&timer, &QTimer::timeout, q, [this] {
            const QPointer<LanPeer> alive(q); sweep(); if (alive) schedule();
        });
        QObject::connect(q, &LanPeer::changed, q, [this] { schedule(); });
        QObject::connect(q, &LanPeer::completed, q, [this] { schedule(); });
    }
    void schedule() {
        const auto now = QDateTime::currentDateTimeUtc(); QDateTime next;
        const auto include = [&](const QDateTime &value) {
            if (value.isValid() && (!next.isValid() || value < next)) next = value;
        };
        if (!qr.isEmpty()) {
            include(offer.expiresAt);
            const auto remaining = now.msecsTo(offer.expiresAt);
            if (remaining > 0) include(now.addMSecs((remaining - 1) % 1000 + 1));
        }
        for (const auto &session : std::as_const(clients)) if (!session.paired) include(session.deadline);
        if (client && !clientPaired) { include(deadline); if (!helloSent) include(connectDeadline); }
        for (const auto &value : std::as_const(requests)) include(value);
        if (!next.isValid()) { timer.stop(); return; }
        const auto delay = std::clamp<qint64>(now.msecsTo(next), 0, (std::numeric_limits<int>::max)());
        timer.start(int(delay));
    }
    void fail(QString message) {
        error = std::move(message); phase = "error"; qr.clear(); joining.code.clear(); clientPaired = false;
        if (client) { auto *socket = client.data(); client = nullptr; socket->disconnect(q); socket->abort(); socket->deleteLater(); }
        const auto pending = requests.keys(); requests.clear(); const QPointer<LanPeer> alive(q);
        const auto revision = lifecycleRevision;
        for (const auto &id : pending) {
            detail::notifyReceiver([&] { emit q->completed(id, protocol::error("connection_lost"), "local"); });
            if (!alive || revision != lifecycleRevision) return;
        }
        detail::notifyReceiver([&] { emit q->changed(); });
    }
    bool pinned(WebSocket *socket) const {
        return socket->peerCertificateFingerprint() == joining.fingerprint;
    }
    void openAddress() {
        if (client) { auto *old = client.data(); client = nullptr; old->disconnect(q); old->abort(); old->deleteLater(); }
        if (addressIndex >= joining.addresses.size()) { fail("Cannot reach the desktop. Use the same Wi-Fi or LAN and allow Society in the firewall. " + connectionError); return; }
        auto *socket = new WebSocket(q); client = socket;
        TlsConfiguration tls;
        if (!pinCertificate(tls, joining.fingerprint)) { fail("Invalid desktop certificate fingerprint."); return; }
        socket->setTlsConfiguration(std::move(tls)); helloSent = false;
        QObject::connect(socket, &WebSocket::connected, q, [this, socket] {
            if (!pinned(socket)) { fail("The desktop certificate does not match the QR code."); return; }
            helloSent = true; phase = "verifying";
            clientNonce = randomCode(); verificationCode = verification(joining, clientId, clientNonce);
            authenticated = false;
            authentication = authenticationContext(joining, clientId, clientNonce);
            const QPointer<LanPeer> alive(q);
            const auto proof = sign("client\n" + authentication);
            if (!alive || client != socket) return;
            if ((signer || verifier) && (!signer || !verifier || proof.isEmpty())) { fail("Account authentication required."); return; }
            send(socket, {{"proof", proof}, {"type", "pair"}, {"host", joining.hostId}, {"code", joining.code}, {"peerId", clientId}, {"name", clientName}, {"nonce", clientNonce}, {"binary", 1}});
            if (!alive || client != socket) return;
            joining.code.clear(); detail::notifyReceiver([&] { emit q->changed(); });
        });
        QObject::connect(socket, &WebSocket::textMessageReceived, q, [this](const QString &text) { clientMessage(parse(text)); });
        QObject::connect(socket, &WebSocket::binaryMessageReceived, q, [this, socket](const QByteArray &frame) {
            if (!clientPaired || !socket->property("iish.binary").toBool()) { fail("Unnegotiated binary frame."); return; }
            clientMessage(BinaryFrame::decode(frame));
        });
        QObject::connect(socket, &WebSocket::errorOccurred, q, [this, socket] {
            connectionError = socket->errorString();
            if (!helloSent && !stopping) openAddress(); else if (!stopping) fail("The local connection failed. Scan a new QR code.");
        });
        QObject::connect(socket, &WebSocket::disconnected, q, [this] { if (!stopping) fail("The desktop disconnected. Scan a new QR code to reconnect."); });
        QUrl url; url.setScheme("wss"); url.setHost(joining.addresses[addressIndex++]); url.setPort(joining.port);
        connectDeadline = QDateTime::currentDateTimeUtc().addSecs(4); schedule(); socket->open(url);
    }
    void clientMessage(const QJsonObject &m) {
        const QPointer<LanPeer> alive(q);
        const auto source = client;
        if (!source) return;
        const auto type = m.value("type").toString();
        if (type == "error") { fail(m.value("error").toString("Pairing failed. Scan a new QR code.")); return; }
        if ((type == "verify" || type == "ready") && (signer || verifier)) {
            const bool accepted = verify("host\n" + authentication, m.value("proof").toObject());
            if (!alive || !source || source != client) return;
            if (!accepted) { fail("Host account authentication failed."); return; }
            authenticated = true;
        }
        if (type == "verify" && phase == "verifying" && m.value("host").toString() == joining.hostId) {
            phase = "confirming"; deadline = QDateTime::currentDateTimeUtc().addSecs(60); detail::notifyReceiver([&] { emit q->changed(); }); return;
        }
        if (type == "ready" && (phase == "verifying" || phase == "confirming") && m.value("host").toString() == joining.hostId) {
            phase = "verifying";
            const auto result = m.value("files").toObject();
            if (!result.value("ok").toBool() || !result.value("entries").isArray()) { fail("The desktop could not open its Files. Pairing was not completed."); return; }
            send(client, {{"type", "confirm"}}); return;
        }
        if (type == "paired" && phase == "verifying" && m.value("host").toString() == joining.hostId) {
            if ((signer || verifier) && !authenticated) { fail("Host account authentication required."); return; }
            clientPaired = true; phase = "paired"; peerName = m.value("name").toString();
            client->setProperty("iish.binary", m.value("binary") == 1);
            const auto host = joining.hostId;
            detail::notifyReceiver([&] { emit q->changed(); });
            if (alive && source && source == client && clientPaired) detail::notifyReceiver([&] { emit q->paired(host); });
            return;
        }
        if (type == "response" && clientPaired) {
            const auto id = m.value("id").toString(); if (!requests.remove(id)) return;
            detail::notifyReceiver([&] { emit q->completed(id, m.value("result").toObject(), "local"); }); return;
        }
        fail("The desktop returned an invalid local pairing response.");
    }
    void hostMessage(WebSocket *socket, const QJsonObject &m) {
        if (!clients.contains(socket)) return;
        const QPointer<LanPeer> alive(q);
        const QPointer<WebSocket> source(socket);
        const auto revision = lifecycleRevision;
        const auto current = [&] { return alive && source && revision == lifecycleRevision && clients.contains(socket); };
        const auto reject = [&](const QString &message) {
            send(socket, {{"type", "error"}, {"error", message}});
            if (current()) socket->close();
        };
        // Never keep a mutable QHash reference across callbacks or sends.
        auto session = clients.value(socket);
        const auto type = m.value("type").toString();
        if (type == "pair" && session.id.isEmpty()) {
            const auto id = m.value("peerId").toString(), name = m.value("name").toString();
            if (qr.isEmpty() || offer.expiresAt <= QDateTime::currentDateTimeUtc() || m.value("host").toString() != offer.hostId
                || !sameCode(m.value("code").toString(), offer.code) || !identifier(id) || id == offer.hostId || name.isEmpty() || name.size() > 128
                || (!expectedPeer.isEmpty() && (expectedPeer != id || !hexToken(m.value("nonce").toString())))) {
                reject("This QR code is expired, cancelled, or already used. Show a new QR code."); return;
            }
            for (const auto &other : std::as_const(clients)) if (other.id == id) { reject("This device is already connected."); return; }
            session.authentication = authenticationContext(offer, id, m.value("nonce").toString());
            const bool denied = (signer || verifier) && (!signer || !verifier || !hexToken(m.value("nonce").toString())
                || !verify("client\n" + session.authentication, m.value("proof").toObject()));
            if (!current()) return;
            if (denied) {
                reject("Device account authentication failed."); return;
            }
            const auto proof = sign("host\n" + session.authentication);
            if (!current()) return;
            if (signer && proof.isEmpty()) { reject("Host account authentication expired."); return; }
            // Consume before opening Files or reporting success. No iisacc cookie is involved.
            verificationCode = expectedPeer.isEmpty() ? QString() : verification(offer, id, m.value("nonce").toString());
            session.binary = m.value("binary") == 1;
            offer.code.clear(); qr.clear(); session.id = id; session.name = name; session.deadline = QDateTime::currentDateTimeUtc().addSecs(expectedPeer.isEmpty() ? 15 : 60);
            session.awaitingApproval = !expectedPeer.isEmpty();
            clients[socket] = session;
            if (session.awaitingApproval) {
                phase = "confirming"; peerName = name;
                send(socket, {{"proof", proof}, {"type", "verify"}, {"host", offer.hostId}});
                if (current()) detail::notifyReceiver([&] { emit q->changed(); });
                return;
            }
            phase = "verifying"; peerName = name;
            const auto files = handle(id, {{"op", "list"}, {"path", ""}});
            if (!current()) return;
            if (!files.value("ok").toBool() || !files.value("entries").isArray()) {
                error = "The desktop could not open its Files."; phase = "error"; reject(error);
            } else {
                send(socket, {{"proof", proof}, {"type", "ready"}, {"host", offer.hostId}, {"files", files}});
            }
            if (current()) detail::notifyReceiver([&] { emit q->changed(); });
            return;
        }
        if (type == "confirm" && !session.id.isEmpty() && !session.paired && !session.awaitingApproval && session.deadline > QDateTime::currentDateTimeUtc()) {
            clients[socket].paired = true; phase = "paired";
            send(socket, {{"type", "paired"}, {"host", offer.hostId}, {"name", offer.name}, {"binary", session.binary ? 1 : 0}});
            if (!current()) return;
            socket->setProperty("iish.binary", session.binary);
            detail::notifyReceiver([&] { emit q->changed(); });
            if (current()) detail::notifyReceiver([&] { emit q->paired(session.id); });
            return;
        }
        if (type == "request" && session.paired && identifier(m.value("id").toString()) && m.value("payload").isObject()) {
            const auto result = handle(session.id, m.value("payload").toObject());
            if (!current()) return;
            send(socket, {{"type", "response"}, {"id", m.value("id")}, {"result", result}}); return;
        }
        reject("Pair the device before requesting Files.");
    }
    void sweep() {
        const auto now = QDateTime::currentDateTimeUtc(); const QPointer<LanPeer> alive(q);
        const auto revision = lifecycleRevision;
        const auto current = [&] { return alive && revision == lifecycleRevision; };
        if (!qr.isEmpty() && offer.expiresAt <= now) { qr.clear(); offer.code.clear(); phase = "error"; error = "The QR code expired. Show a new code."; detail::notifyReceiver([&] { emit q->changed(); }); }
        else if (!qr.isEmpty()) detail::notifyReceiver([&] { emit q->changed(); });
        if (!current()) return;
        // A close can synchronously replace the host and remove other peers.
        for (auto *socket : clients.keys()) {
            if (!clients.contains(socket) || clients.value(socket).paired || clients.value(socket).deadline > now) continue;
            socket->close();
            if (!current()) return;
        }
        if (client && !clientPaired) {
            if (deadline <= now) fail("Pairing timed out. Check the local network and scan a new QR code.");
            else if (!helloSent && connectDeadline <= now) openAddress();
            if (!current()) return;
        }
        for (const auto &id : requests.keys()) if (requests.value(id) <= now && requests.remove(id)) {
            detail::notifyReceiver([&] { emit q->completed(id, protocol::error("timeout"), "local"); });
            if (!current()) return;
        }
    }
};
LanPeer::LanPeer(QObject *parent) : QObject(parent), d(std::make_unique<Private>(this)) {}
LanPeer::~LanPeer() { d->retiring = true; stop(); }
bool LanPeer::startHost(QString hostId, QString name, RequestHandler handler, QStringList addresses, Address bindAddress) {
    if (d->retiring) return false;
    const QPointer<LanPeer> alive(this);
    const auto revision = d->lifecycleRevision + 1;
    stop();
    if (!alive || revision != d->lifecycleRevision || d->retiring) return false;
#ifndef IIWEBSERVER_LAN_HOST
    Q_UNUSED(hostId); Q_UNUSED(name); Q_UNUSED(handler); Q_UNUSED(addresses); Q_UNUSED(bindAddress);
    d->fail("Only desktop Society can host Files."); return false;
#else
    if (addresses.isEmpty()) addresses = lanAddresses();
    if (addresses.isEmpty()) { d->fail("Connect this desktop to Wi-Fi or Ethernet before showing a QR code."); return false; }
    for (const auto &address : addresses) if (!LanLink::localAddress(address)) { d->fail("A private local IPv4 address is required."); return false; }
    if (!identifier(hostId) || name.isEmpty() || name.size() > 128 || !handler) { d->fail("Invalid local host identity."); return false; }
    const auto tls = createLanIdentity(addresses);
    if (!hasIdentity(tls)) { d->fail("Could not create the desktop TLS identity."); return false; }
    d->server = listener(bindAddress, 0, tls, d->error);
    if (!d->server) { d->fail(d->error); return false; }
    d->handler = std::make_shared<RequestHandler>(std::move(handler));
    d->offer = {addresses, d->server->serverPort(), std::move(hostId), std::move(name),
        certificateFingerprint(tls), {}, {}};
    connect(d->server.get(), &WebSocketServer::newConnection, this, [this] {
        while (d->server->hasPendingConnections()) {
            auto *socket = d->server->nextPendingConnection(); socket->setParent(this);
            if (d->clients.size() >= 8 || !LanLink::localAddress(socket->peerAddress())) { socket->close(); socket->deleteLater(); continue; }
            d->clients.insert(socket, {{}, {}, false, QDateTime::currentDateTimeUtc().addSecs(5)});
            d->schedule();
            connect(socket, &WebSocket::textMessageReceived, this, [this, socket](const QString &text) { d->hostMessage(socket, parse(text)); });
            connect(socket, &WebSocket::binaryMessageReceived, this, [this, socket](const QByteArray &frame) {
                if (!d->clients.value(socket).paired || !socket->property("iish.binary").toBool()) { socket->close(); return; }
                d->hostMessage(socket, BinaryFrame::decode(frame));
            });
            connect(socket, &WebSocket::disconnected, this, [this, socket] {
                const auto previous = d->clients.take(socket); socket->deleteLater();
                if (!previous.id.isEmpty() && !previous.paired && d->phase == "verifying") { d->phase = "error"; d->error = "Pairing was interrupted. Show a new QR code."; }
                detail::notifyReceiver([&] { emit changed(); });
            });
        }
    });
    d->phase = "hosting"; detail::notifyReceiver([&] { emit changed(); });
    return alive && revision == d->lifecycleRevision && !d->retiring;
#endif
}
QString LanPeer::createOffer(int lifetimeSeconds) {
    if (d->retiring || !hosting() || lifetimeSeconds < 1 || lifetimeSeconds > 60) return {};
    const QPointer<LanPeer> alive(this);
    const auto lifecycle = d->lifecycleRevision;
    const auto revision = d->pairingRevision + 1;
    cancelPairing();
    if (!alive || lifecycle != d->lifecycleRevision || revision != d->pairingRevision || d->retiring || !hosting()) return {};
    d->error.clear(); d->phase = "showing"; d->offer.code = randomCode();
    d->offer.expiresAt = QDateTime::currentDateTimeUtc().addSecs(lifetimeSeconds); d->qr = d->offer.encode();
    const auto offer = d->qr;
    detail::notifyReceiver([&] { emit changed(); });
    return alive && lifecycle == d->lifecycleRevision && revision == d->pairingRevision && !d->retiring ? offer : QString{};
}
bool LanPeer::join(const QString &qr, QString peerId, QString name) {
    if (d->retiring) return false;
    const QPointer<LanPeer> alive(this);
    const auto revision = d->lifecycleRevision + 1;
    stop();
    if (!alive || revision != d->lifecycleRevision || d->retiring) return false;
    LanLink link;
    if (!LanLink::decode(qr, &link) || link.expiresAt <= QDateTime::currentDateTimeUtc() || !identifier(peerId)
        || name.isEmpty() || name.size() > 128) { d->fail("This is not a valid, current local Society QR code."); return false; }
    d->joining = link; d->clientId = std::move(peerId); d->clientName = std::move(name); d->phase = "connecting";
    d->deadline = QDateTime::currentDateTimeUtc().addSecs(15); d->addressIndex = 0;
    d->openAddress();
    if (!alive || revision != d->lifecycleRevision || d->retiring) return false;
    detail::notifyReceiver([&] { emit changed(); });
    return alive && revision == d->lifecycleRevision && !d->retiring;
}
void LanPeer::cancelPairing() {
    if (d->retiring) return;
    ++d->pairingRevision;
    d->qr.clear(); d->offer.code.clear(); d->expectedPeer.clear(); d->verificationCode.clear();
    for (auto *socket : d->clients.keys()) if (!d->clients.value(socket).paired) { socket->disconnect(this); d->clients.remove(socket); socket->abort(); socket->deleteLater(); }
    if (d->client && !d->clientPaired) { auto *socket = d->client.data(); d->client = nullptr; socket->disconnect(this); socket->abort(); socket->deleteLater(); }
    d->phase = hosting() ? "hosting" : d->clientPaired ? "paired" : "idle"; d->error.clear(); detail::notifyReceiver([&] { emit changed(); });
}
void LanPeer::stop() {
    const QPointer<LanPeer> alive(this);
    const auto revision = ++d->lifecycleRevision;
    ++d->pairingRevision;
    d->stopping = true; d->timer.stop(); d->server.reset();
    if (d->client) { auto *socket = d->client.data(); d->client = nullptr; socket->disconnect(this); socket->abort(); socket->deleteLater(); }
    for (auto *socket : d->clients.keys()) { socket->disconnect(this); socket->abort(); socket->deleteLater(); }
    d->clients.clear(); d->clientPaired = false; d->handler = {}; d->offer = {}; d->joining = {}; d->qr.clear(); d->error.clear(); d->peerName.clear();
    d->expectedPeer.clear(); d->verificationCode.clear(); d->clientNonce.clear();
    d->phase = "idle"; d->connectionError.clear(); const auto requests = d->requests.keys();
    // A destructor must not call observers whose storage may already have
    // expired. Explicit stop retains its normal completion and change events.
    if (d->retiring) { d->requests.clear(); return; }
    for (const auto &id : requests) {
        if (d->requests.remove(id)) detail::notifyReceiver([&] { emit completed(id, protocol::error("stopped"), "local"); });
        if (!alive || revision != d->lifecycleRevision) return;
    }
    d->stopping = false; detail::notifyReceiver([&] { emit changed(); });
}
void LanPeer::setPairingAuthentication(PairingSigner signer, PairingVerifier verifier) {
    if (d->retiring) return;
    const QPointer<LanPeer> alive(this);
    const auto revision = d->lifecycleRevision + 1;
    stop();
    if (!alive || revision != d->lifecycleRevision || d->retiring) return;
    d->signer = signer ? std::make_shared<PairingSigner>(std::move(signer)) : nullptr;
    d->verifier = verifier ? std::make_shared<PairingVerifier>(std::move(verifier)) : nullptr;
}
bool LanPeer::hosting() const { return bool(d->server); }
QString LanPeer::createDeviceOffer(const QString &peerId, int lifetimeSeconds) {
    if (!identifier(peerId) || peerId == d->offer.hostId) return {};
    const auto link = createOffer(lifetimeSeconds);
    if (!link.isEmpty()) d->expectedPeer = peerId;
    return link;
}
QString LanPeer::verificationCode() const { return d->phase == "confirming" ? d->verificationCode : QString(); }
bool LanPeer::confirmDevice() {
    if (d->phase != "confirming") return false;
    for (auto *socket : d->clients.keys()) {
        auto &session = d->clients[socket];
        if (!session.awaitingApproval || session.deadline <= QDateTime::currentDateTimeUtc()) continue;
        session.awaitingApproval = false; session.deadline = QDateTime::currentDateTimeUtc().addSecs(15);
        // Do not hold the session reference across arbitrary provider calls.
        const auto id = session.id;
        const QPointer<LanPeer> alive(this);
        const QPointer<WebSocket> source(socket);
        const auto revision = d->lifecycleRevision;
        const auto current = [&] {
            return alive && source && revision == d->lifecycleRevision && d->clients.contains(socket);
        };
        const auto proof = d->sign("host\n" + session.authentication);
        if (!current()) return false;
        if (d->signer && proof.isEmpty()) { socket->close(); return false; }
        const auto files = d->handle(id, {{"op", "list"}, {"path", ""}});
        if (!current()) return false;
        if (!files.value("ok").toBool() || !files.value("entries").isArray()) {
            d->error = "The desktop could not open its Files."; d->phase = "error";
            send(socket, {{"type", "error"}, {"error", d->error}});
            if (current()) socket->close();
            if (current()) detail::notifyReceiver([&] { emit changed(); });
            return false;
        }
        d->phase = "verifying";
        if (!send(socket, {{"proof", proof}, {"type", "ready"}, {"host", d->offer.hostId}, {"files", files}}) || !current()) return false;
        detail::notifyReceiver([&] { emit changed(); });
        return current();
    }
    return false;
}
bool LanPeer::connected() const { return d->clientPaired; }
bool LanPeer::binaryTransferEnabled() const { return d->clientPaired && d->client && d->client->property("iish.binary").toBool(); }
QString LanPeer::phase() const { return d->phase; }
QString LanPeer::errorString() const { return d->error; }
QString LanPeer::qrText() const { return d->qr; }
QString LanPeer::peerName() const { return d->peerName; }
int LanPeer::secondsRemaining() const { return d->qr.isEmpty() ? 0 : qMax(0, int((QDateTime::currentDateTimeUtc().msecsTo(d->offer.expiresAt) + 999) / 1000)); }
QJsonArray LanPeer::peers() const {
    QJsonArray result;
    if (d->clientPaired) result.append(QJsonObject{{"peerId", d->joining.hostId}, {"name", d->peerName}});
    return result;
}
QStringList LanPeer::pairedDeviceIds() const {
    QStringList result;
    if (d->clientPaired) result.append(d->joining.hostId);
    for (const auto &session : d->clients) if (session.paired) result.append(session.id);
    return result;
}
QString LanPeer::request(const QString &host, const QJsonObject &payload) {
    const auto id = uuid();
    if (!d->clientPaired || host != d->joining.hostId || d->requests.size() >= 32 || QJsonDocument(payload).toJson(QJsonDocument::Compact).size() > WireLimit - 1024) {
        QTimer::singleShot(0, this, [this, id] { detail::notifyReceiver([&] { emit completed(id, protocol::error("not_connected_or_busy"), "local"); }); }); return id;
    }
    d->requests.insert(id, QDateTime::currentDateTimeUtc().addSecs(15));
    d->schedule();
    QTimer::singleShot(0, this, [this, id, payload] {
        if (!d->requests.contains(id)) return;
        const QPointer<LanPeer> alive(this);
        const auto revision = d->lifecycleRevision;
        if (!send(d->client, {{"type", "request"}, {"id", id}, {"payload", payload}})
            && alive && revision == d->lifecycleRevision && d->requests.contains(id)) d->fail("The local connection closed.");
    });
    return id;
}
}
