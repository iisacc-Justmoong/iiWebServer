#include "../Transport/Notification.h"
#include "WebServer.h"
#include "Protocol.h"
#include <QCryptographicHash>
#include <QPointer>
#include <QTimer>
#include <QTimeZone>
#include <algorithm>
#include <limits>
#include <utility>

namespace iiWebServer {
using namespace protocol;
class Peer::Private {
public:
    struct Pending { QString peer; QJsonObject payload; QString transport; QPointer<WebSocket> socket; QDateTime deadline; };
    struct Ticket { QString peer; QDateTime expires; };
    struct Link { QString peer, ticket, fingerprint; QDateTime expires, deadline; bool outgoing = false, authenticated = false; };
    struct Attempt { QStringList urls; QString ticket, fingerprint; QDateTime expires; };
    Peer *q;
    PeerOptions options;
    // A request may synchronously stop or replace its own host. Retain the
    // original handler only for the duration of the active invocation.
    std::shared_ptr<const RequestHandler> handler;
    WebSocket relay;
    std::unique_ptr<WebSocketServer> server;
    QHash<QString, Pending> requests;
    QHash<QString, Ticket> tickets;
    QHash<WebSocket *, Link> links;
    QHash<QString, QPointer<WebSocket>> outbound;
    QHash<QString, Attempt> attempts;
    QSet<QString> connecting;
    QTimer timer, retry, authTimer;
    QJsonArray directory;
    QString account, error;
    bool running = false, ready = false, fatal = false, requireBoundDevice = false, retiring = false;
    // Changes whenever a caller replaces or stops the transport. Direct
    // notification handlers may reenter, so an older operation must not
    // resume cleanup or install its options over the newer one.
    quint64 lifecycleRevision = 0;
    int backoff = 1000;
    explicit Private(Peer *owner) : q(owner) {

        timer.setParent(q); timer.setObjectName(QStringLiteral("Peer.deadline"));
        timer.setSingleShot(true); timer.setTimerType(Qt::PreciseTimer);
        retry.setSingleShot(true); authTimer.setInterval(30000);
        QObject::connect(&timer, &QTimer::timeout, q, [this] {
            const QPointer<Peer> alive(q); sweep(); if (alive) schedule();
        });
        QObject::connect(&retry, &QTimer::timeout, q, [this] { openRelay(); });
        QObject::connect(&authTimer, &QTimer::timeout, q, [this] { authenticate(); });
        QObject::connect(&relay, &WebSocket::connected, q, [this] {
            if (!running) return;
            authTimer.start();
            authenticate();
        });
        QObject::connect(&relay, &WebSocket::errorOccurred, q, [this] {
            if (!running) return;
            const QPointer<Peer> alive(q);
            const auto revision = lifecycleRevision;
            if (error.isEmpty()) error = relay.errorString(); detail::notifyReceiver([&] { emit q->stateChanged(); });
            if (alive && revision == lifecycleRevision) scheduleReconnect();
        });
        QObject::connect(&relay, &WebSocket::disconnected, q, [this] {
            // Explicit stop owns its terminal completions. Do not reenter it
            // through a synchronous disconnect from the retiring transport.
            if (!running) return;
            const QPointer<Peer> alive(q);
            const auto revision = lifecycleRevision;
            authTimer.stop(); ready = false; directory = {}; account.clear();
            resetLocal();
            for (const auto &id : requests.keys()) {
                finish(id, protocol::error("connection_lost"));
                if (!alive || revision != lifecycleRevision) return;
            }
            detail::notifyReceiver([&] { emit q->stateChanged(); }); if (!alive || revision != lifecycleRevision) return;
            detail::notifyReceiver([&] { emit q->peersChanged(); }); if (alive && revision == lifecycleRevision) scheduleReconnect();
        });
        QObject::connect(&relay, &WebSocket::textMessageReceived, q, [this](const QString &m) { message(parse(m)); });
    }
    void schedule() {
        if (!running) { timer.stop(); return; }
        const auto now = QDateTime::currentDateTimeUtc(); QDateTime next;
        const auto include = [&](const QDateTime &value) {
            const auto deadline = value.isValid() ? value : now;
            if (!next.isValid() || deadline < next) next = deadline;
        };
        for (const auto &request : std::as_const(requests)) include(request.deadline);
        for (const auto &ticket : std::as_const(tickets)) include(ticket.expires);
        for (const auto &link : std::as_const(links)) include(link.authenticated ? link.expires : link.deadline);
        if (!next.isValid()) { timer.stop(); return; }
        timer.start(int(std::clamp<qint64>(now.msecsTo(next), 0, (std::numeric_limits<int>::max)())));
    }
    void scheduleReconnect() {
        if (running && !fatal && !retry.isActive()) { retry.start(backoff); backoff = qMin(backoff * 2, 30000); }
    }
    void openRelay() {
        if (!running) return;
        relay.setTlsConfiguration(options.relayTls);
        relay.open(options.relayUrl);
    }
    void authenticate() { send(&relay, {{"type", "auth"}, {"credential", QString::fromUtf8(options.credential)}}); }
    void resetLocal() {
        const auto sockets = links.keys(); links.clear(); outbound.clear(); attempts.clear(); connecting.clear(); tickets.clear();
        schedule();
        for (auto *s : sockets) { s->disconnect(q); s->abort(); s->deleteLater(); }
    }
    void finish(const QString &id, const QJsonObject &result) {
        if (!requests.contains(id)) return;
        const auto request = requests.take(id);
        schedule();
        detail::notifyReceiver([&] { emit q->completed(id, result, request.transport); });
    }
    void remote(const QString &peer) {
        connecting.remove(peer); attempts.remove(peer);
        const QPointer<Peer> alive(q);
        const auto revision = lifecycleRevision;
        for (const auto &id : requests.keys()) {
            if (!alive || revision != lifecycleRevision) return;
            if (!requests.contains(id)) continue;
            auto &r = requests[id]; if (r.peer != peer || !r.transport.isEmpty()) continue;
            const auto remaining = QDateTime::currentDateTimeUtc().msecsTo(r.deadline);
            if (remaining <= 0) { finish(id, protocol::error("timeout")); if (!alive) return; continue; }
            r.transport = "remote";
            // Account for time already spent finding or connecting to the
            // host. The client still enforces its own end-to-end deadline.
            const auto lifetime = int(qMin(remaining, qint64(MaximumRelayRequestLifetimeMs)));
            if (!send(&relay, {{"type", "request"}, {"id", id}, {"peerId", peer},
                               {"timeoutMs", lifetime}, {"payload", r.payload}})) {
                if (!alive || revision != lifecycleRevision) return;
                finish(id, protocol::error("connection_lost")); if (!alive) return;
            }
        }
    }
    void local(WebSocket *socket) {
        if (!links.contains(socket) || !links[socket].authenticated) return;
        const auto peer = links[socket].peer;
        connecting.remove(peer); attempts.remove(peer);
        const QPointer<Peer> alive(q);
        const auto revision = lifecycleRevision;
        for (const auto &id : requests.keys()) {
            if (!alive || revision != lifecycleRevision || !links.contains(socket)) return;
            if (!requests.contains(id)) continue;
            auto &r = requests[id]; if (r.peer != peer || !r.transport.isEmpty()) continue;
            r.transport = "local"; r.socket = socket;
            if (!send(socket, {{"type", "request"}, {"id", id}, {"payload", r.payload}})) {
                if (!alive || revision != lifecycleRevision) return;
                finish(id, protocol::error("connection_lost"));
            }
        }
    }
    void startRequest(const QString &id) {
        if (!requests.contains(id)) return;
        const auto peer = requests[id].peer;
        if (!ready) { finish(id, protocol::error("not_connected")); return; }
        bool exists = false; for (const auto &entry : directory) if (entry.toObject().value("peerId") == peer) exists = true;
        if (!exists) { finish(id, protocol::error("host_unavailable")); return; }
        auto *socket = outbound.value(peer).data();
        if (socket && links.contains(socket) && links[socket].authenticated && links[socket].expires > QDateTime::currentDateTimeUtc()) { local(socket); return; }
        if (!options.localEnabled) { remote(peer); return; }
        if (!connecting.contains(peer)) {
            connecting.insert(peer);
            send(&relay, {{"type", "connect"}, {"peerId", peer}});
        }
    }
    bool onLink(const QUrl &url) const {
        const auto address = Address::parse(url.host().toStdString());
        if (!address || address->is_multicast() || address->is_unspecified() || address->string() == "255.255.255.255") return false;
        if (address->is_loopback()) return loopback(options.relayUrl.host());
        for (const auto &entry : ii::network::interfaces()) {
            const auto own = Address::parse(entry.address);
            if (!own || !entry.prefix_length) continue;
            const auto subnet = ii::network::IpSubnet{*own, entry.prefix_length};
            if (subnet.contains(*address)) {
                if (address->family() == ii::network::AddressFamily::ipv4 && entry.prefix_length < 32) {
                    const auto &bytes = address->bytes();
                    const auto host = (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16) | (std::uint32_t(bytes[2]) << 8) | bytes[3];
                    const auto mask = std::uint32_t(0xffffffffu >> entry.prefix_length);
                    if ((host & mask) == mask) continue;
                }
                return true;
            }
        }
        return false;
    }
    void nextLocal(const QString &peer) {
        if (!running || !ready || !connecting.contains(peer)) return;
        auto &a = attempts[peer];
        if (a.urls.isEmpty() || a.expires <= QDateTime::currentDateTimeUtc()) { remote(peer); return; }
        const QUrl url(a.urls.takeFirst());
        auto *s = new WebSocket(q);
        links.insert(s, {peer, a.ticket, a.fingerprint, a.expires, QDateTime::currentDateTimeUtc().addMSecs(options.localTimeoutMs), true, false});
        schedule();
        outbound.insert(peer, s);
        if (url.scheme() == "wss") {
            TlsConfiguration tls;
            if (!pinCertificate(tls, a.fingerprint)) { lost(s); return; }
            s->setTlsConfiguration(std::move(tls));
        }
        QObject::connect(s, &WebSocket::connected, q, [this, s, url] {
            if (!links.contains(s)) return;
            if (url.scheme() == "wss" && s->peerCertificateFingerprint() != links[s].fingerprint) { s->abort(); return; }
            send(s, {{"type", "hello"}, {"ticket", links[s].ticket}});
        });
        attach(s);
        QObject::connect(s, &WebSocket::errorOccurred, q, [this, s] { lost(s); });
        s->open(url);
    }
    void lost(WebSocket *s) {
        if (!links.contains(s)) return;
        const auto l = links.take(s);
        schedule();
        if (outbound.value(l.peer) == s) outbound.remove(l.peer);
        s->disconnect(q); s->abort(); s->deleteLater();
        const QPointer<Peer> alive(q);
        const auto revision = lifecycleRevision;
        for (const auto &id : requests.keys()) if (requests.value(id).socket == s) {
            finish(id, protocol::error("connection_lost"));
            if (!alive || revision != lifecycleRevision) return;
        }
        if (l.outgoing && !l.authenticated) QTimer::singleShot(0, q, [this, revision, peer = l.peer] {
            if (revision == lifecycleRevision && running) nextLocal(peer);
        });
    }
    QJsonObject handle(QString peer, const QJsonObject &payload) {
        if (!ready || !options.hostFiles || !handler) return protocol::error("not_hosting");
        const auto current = handler;
        try { return (*current)(peer, payload); } catch (...) { return protocol::error("host_error"); }
    }
    void attach(WebSocket *s) {
        QObject::connect(s, &WebSocket::disconnected, q, [this, s] { lost(s); });
        QObject::connect(s, &WebSocket::binaryMessageReceived, s, [s] { s->close(); });
        QObject::connect(s, &WebSocket::textMessageReceived, q, [this, s](const QString &text) {
            if (!links.contains(s)) return;
            auto &l = links[s]; const auto m = parse(text); const auto type = m.value("type").toString();
            if (!l.authenticated) {
                if (l.outgoing && type == "hello" && m.value("ok").toBool()) { l.authenticated = true; schedule(); local(s); return; }
                const auto ticket = m.value("ticket").toString();
                if (!l.outgoing && type == "hello" && ready && tickets.contains(ticket) && tickets[ticket].expires > QDateTime::currentDateTimeUtc()) {
                    const auto t = tickets.take(ticket); l.peer = t.peer; l.expires = t.expires; l.authenticated = true; schedule();
                    send(s, {{"type", "hello"}, {"ok", true}}); return;
                }
                s->close(1008, "Ticket required"); return;
            }
            if (!ready || l.expires <= QDateTime::currentDateTimeUtc()) { s->close(); return; }
            if (type == "request" && !l.outgoing && identifier(m.value("id").toString()) && m.value("payload").isObject()) {
                const QPointer<Peer> alive(q);
                const auto revision = lifecycleRevision;
                const auto result = handle(l.peer, m.value("payload").toObject());
                if (!alive || revision != lifecycleRevision || !links.contains(s)) return;
                send(s, {{"type", "response"}, {"id", m.value("id")}, {"result", result}}); return;
            }
            const auto id = m.value("id").toString();
            if (type == "response" && l.outgoing && requests.contains(id) && requests[id].socket == s) { finish(id, m.value("result").toObject()); return; }
            s->close(1002, "Invalid local message");
        });
    }
    QJsonArray localUrls() const {
        QJsonArray result; if (!server) return result;
        auto addresses = options.localAddresses;
        if (addresses.isEmpty()) {
            if (options.listenAddress.is_loopback()) addresses.append(QString::fromStdString(options.listenAddress.string()));
            else for (const auto &entry : ii::network::interfaces())
                if (!entry.loopback && entry.family == ii::network::AddressFamily::ipv4) addresses.append(QString::fromStdString(entry.address));
        }
        for (const auto &address : addresses) {
            QUrl url; url.setScheme(!hasIdentity(options.localTls) ? "ws" : "wss");
            url.setHost(address); url.setPort(server->serverPort()); result.append(url.toString());
        }
        return result;
    }
    void message(const QJsonObject &m) {
        const auto type = m.value("type").toString();
        if (type == "authenticated") {
            if (requireBoundDevice && (m.value("deviceBound") != true || m.value("deviceId").toString() != options.peerId)) {
                const QPointer<Peer> alive(q);
                error = "device_binding_required"; fatal = true; relay.close(); if (alive) detail::notifyReceiver([&] { emit q->stateChanged(); }); return;
            }
            account = m.value("accountId").toString();
            send(&relay, {{"type", "register"}, {"peerId", options.peerId}, {"name", options.name},
                {"service", options.service}, {"host", options.hostFiles}, {"metadata", options.metadata}, {"localUrls", localUrls()},
                {"fingerprint", certificateFingerprint(options.localTls)}}); return;
        }
        if (type == "registered") { ready = true; backoff = 1000; error.clear(); detail::notifyReceiver([&] { emit q->stateChanged(); }); return; }
        if (type == "error") {
            error = m.value("error").toString();
            // The managed relay deliberately reports both a revoked session
            // and an unavailable account verifier as unauthenticated. Keep
            // access closed, but let the existing bounded reconnect backoff
            // recover when the authority becomes available again. Explicit
            // binding and other protocol errors remain terminal.
            fatal = !(requireBoundDevice && error == QLatin1String("unauthenticated"));
            detail::notifyReceiver([&] { emit q->stateChanged(); }); return;
        }
        if (!ready) return;
        if (type == "pairing") { detail::notifyReceiver([&] { emit q->pairingEvent(m); }); return; }
        if (type == "peers") {
            directory = m.value("peers").toArray();
            QSet<QString> active; for (const auto &entry : directory) active.insert(entry.toObject().value("peerId").toString());
            const QPointer<Peer> alive(q);
            const auto revision = lifecycleRevision;
            for (auto *s : links.keys()) {
                if (links.contains(s) && !active.contains(links[s].peer) && links[s].outgoing) lost(s);
                if (!alive || revision != lifecycleRevision) return;
            }
            detail::notifyReceiver([&] { emit q->peersChanged(); }); return;
        }
        if (type == "ticket") {
            if (tickets.size() >= 128) return;
            tickets.insert(m.value("ticket").toString(), {m.value("peerId").toString(), QDateTime::fromMSecsSinceEpoch(m.value("expires").toString().toLongLong(), QTimeZone::UTC)}); schedule(); return;
        }
        if (type == "connect") {
            const auto peer = m.value("peerId").toString(); if (!connecting.contains(peer)) return;
            const auto info = m.value("descriptor").toObject(); QStringList urls;
            for (const auto &value : info.value("localUrls").toArray()) {
                const QUrl url(value.toString()); if (endpoint(url, "wss", "ws") && onLink(url)) urls.append(url.toString());
            }
            attempts.insert(peer, {urls, m.value("ticket").toString(), info.value("fingerprint").toString(),
                QDateTime::fromMSecsSinceEpoch(m.value("expires").toString().toLongLong(), QTimeZone::UTC)});
            nextLocal(peer); return;
        }
        if (type == "request") {
            const QPointer<Peer> alive(q);
            const auto revision = lifecycleRevision;
            const auto result = handle(m.value("peerId").toString(), m.value("payload").toObject());
            if (!alive || revision != lifecycleRevision || !ready) return;
            send(&relay, {{"type", "response"}, {"id", m.value("id")}, {"result", result}}); return;
        }
        const auto id = m.value("id").toString();
        if (type == "response" && requests.contains(id) && requests[id].transport == "remote") finish(id, m.value("result").toObject());
    }
    void sweep() {
        const auto now = QDateTime::currentDateTimeUtc(); const QPointer<Peer> alive(q);
        const auto revision = lifecycleRevision;
        for (const auto &id : requests.keys()) {
            const auto deadline = requests.value(id).deadline;
            if (!deadline.isValid() || deadline <= now) finish(id, protocol::error("timeout"));
            if (!alive || revision != lifecycleRevision) return;
        }
        for (const auto &ticket : tickets.keys()) if (!tickets[ticket].expires.isValid() || tickets[ticket].expires <= now) tickets.remove(ticket);
        for (auto *s : links.keys()) {
            const auto l = links.value(s);
            const auto deadline = l.authenticated ? l.expires : l.deadline;
            if (!deadline.isValid() || deadline <= now) { lost(s); if (!alive || revision != lifecycleRevision) return; }
        }
    }
};
Peer::Peer(QObject *parent) : QObject(parent), d(std::make_unique<Private>(this)) {}
// Receivers may borrow stack state already released during unwinding. An
// explicit stop notifies them. Destruction only detaches and reclaims I/O.
Peer::~Peer() {
    d->retiring = true;
    d->relay.disconnect(this);
    stop();
}
bool Peer::requireDeviceBinding(bool required) {
    if (d->running || d->retiring) return false;
    // A direct stop observer may change the binding policy before an older
    // start resumes. Treat an actual policy change as a newer transport intent
    // so the older start cannot silently use a different authorization mode.
    if (d->requireBoundDevice != required) {
        d->requireBoundDevice = required;
        ++d->lifecycleRevision;
    }
    return true;
}
bool Peer::start(const PeerOptions &options, RequestHandler handler) {
    if (d->retiring) return false;
    const QPointer<Peer> alive(this);
    const auto revision = d->lifecycleRevision + 1;
    stop();
    if (!alive || revision != d->lifecycleRevision || d->retiring) return false;
    d->error.clear();
    if (!endpoint(options.relayUrl, "wss", "ws") || options.credential.isEmpty() || options.credential.size() > 16384
        || !identifier(options.peerId) || !identifier(options.service) || options.name.size() > 128
        || options.localTimeoutMs < 50 || options.localTimeoutMs > 10000 || options.requestTimeoutMs < 100 || options.requestTimeoutMs > MaximumRelayRequestLifetimeMs) {
        d->error = "Invalid peer identity, credential, URL or timeout."; detail::notifyReceiver([&] { emit stateChanged(); }); return false;
    }
    d->options = options;
    if (handler) d->handler = std::make_shared<RequestHandler>(std::move(handler));
    d->fatal = false; d->backoff = 1000;
    if (options.localEnabled && options.localHostingEnabled && options.hostFiles) {
        d->server = listener(options.listenAddress, options.localPort, options.localTls, d->error);
        if (!d->server) { detail::notifyReceiver([&] { emit stateChanged(); }); return false; }
        connect(d->server.get(), &WebSocketServer::newConnection, this, [this] {
            while (d->server->hasPendingConnections()) {
                auto *s = d->server->nextPendingConnection(); s->setParent(this);
                if (d->links.size() >= 64) { s->close(); s->deleteLater(); continue; }
                Private::Link link; link.deadline = QDateTime::currentDateTimeUtc().addSecs(5);
                d->links.insert(s, link); d->attach(s); d->schedule();
            }
        });
    }
    d->running = true; d->openRelay();
    return alive && revision == d->lifecycleRevision && !d->retiring;
}
void Peer::stop() {
    const QPointer<Peer> alive(this);
    const auto revision = ++d->lifecycleRevision;
    d->running = false; d->retry.stop(); d->authTimer.stop(); d->timer.stop();
    d->server.reset(); d->resetLocal();
    d->ready = false; d->relay.abort();
    if (!alive || revision != d->lifecycleRevision) return;
    if (d->retiring) { d->requests.clear(); return; }
    for (const auto &id : d->requests.keys()) {
        d->finish(id, protocol::error("stopped"));
        if (!alive || revision != d->lifecycleRevision) return;
    }
    d->directory = {}; d->account.clear(); d->options.credential.clear(); d->handler = {};
    detail::notifyReceiver([&] { emit stateChanged(); }); if (alive && revision == d->lifecycleRevision) detail::notifyReceiver([&] { emit peersChanged(); });
}
bool Peer::isReady() const { return d->ready; }
QJsonArray Peer::peers() const { return d->directory; }
QString Peer::accountId() const { return d->account; }
QString Peer::errorString() const { return d->error; }
quint16 Peer::localPort() const { return d->server ? d->server->serverPort() : 0; }
void Peer::refreshPeers() { if (d->ready) send(&d->relay, {{"type", "list"}}); }
QString Peer::request(const QString &peer, const QJsonObject &payload) {
    const auto id = uuid();
    if (d->requests.size() >= 32 || QJsonDocument(payload).toJson(QJsonDocument::Compact).size() > WireLimit - 1024) {
        QTimer::singleShot(0, this, [this, id] { detail::notifyReceiver([&] { emit completed(id, protocol::error("request_too_large_or_busy"), {}); }); }); return id;
    }
    d->requests.insert(id, {peer, payload, {}, {}, QDateTime::currentDateTimeUtc().addMSecs(d->options.requestTimeoutMs)});
    d->schedule();
    QTimer::singleShot(0, this, [this, id] { d->startRequest(id); }); return id;
}
QString Peer::createPairingOffer() {
    const auto id = uuid();
    if (d->ready) send(&d->relay, {{"type", "pair-offer"}, {"id", id}});
    else QTimer::singleShot(0, this, [this, id] { detail::notifyReceiver([&] { emit pairingEvent({{"id", id}, {"status", "error"}, {"error", "not_connected"}}); }); });
    return id;
}
QString Peer::claimPairingOffer(const QString &code, const QString &host) {
    const auto id = uuid();
    if (d->ready) send(&d->relay, {{"type", "pair-claim"}, {"id", id}, {"code", code}, {"host", host}});
    else QTimer::singleShot(0, this, [this, id] { detail::notifyReceiver([&] { emit pairingEvent({{"id", id}, {"status", "error"}, {"error", "not_connected"}}); }); });
    return id;
}
void Peer::confirmPairing(const QString &id) { if (d->ready) send(&d->relay, {{"type", "pair-confirm"}, {"pairingId", id}}); }
void Peer::cancelPairing(const QString &id) { if (d->ready && !id.isEmpty()) send(&d->relay, {{"type", "pair-cancel"}, {"id", id}}); }
}
