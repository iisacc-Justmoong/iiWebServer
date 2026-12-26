#include "WebServer.h"
#include "Protocol.h"
#include <QPointer>
#include <QCryptographicHash>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QTimer>
#include <algorithm>
#include <limits>
#include <utility>

namespace iiWebServer {
using namespace protocol;
class RelayServer::Private {
public:
    struct Session {
        Principal principal;
        QString id, service, name, verifiedDevice;
        QJsonObject descriptor;
        bool authenticating = false, closing = false;
        QDateTime connected = QDateTime::currentDateTimeUtc();
        QDateTime pairingWindow;
        int pairingAttempts = 0;
    };
    struct Route { QPointer<WebSocket> client, host; QString id; QDateTime expires; };
    struct Offer { QPointer<WebSocket> host; QString request; QDateTime expires; };
    struct Pair { QPointer<WebSocket> host, client; QString hostRequest, clientRequest; QDateTime expires; };
    RelayServer *q;
    // A provider may release its relay during a synchronous completion. Keep
    // the active callable alive without extending the relay's lifetime.
    std::shared_ptr<const Authenticator> auth;
    std::shared_ptr<const DeviceAuthenticator> deviceAuth;
    std::unique_ptr<WebSocketServer> server;
    QHash<WebSocket *, Session> sessions;
    QHash<QString, Route> routes;
    QHash<QByteArray, Offer> offers; // Only SHA-256 hashes of QR codes are retained.
    QHash<QString, Pair> pairs;
    QTimer timer, heartbeat;
    QString error;
    bool running = false;
    explicit Private(RelayServer *owner, Authenticator a) : q(owner) {
        if (a) auth = std::make_shared<Authenticator>(std::move(a));
        timer.setParent(q); timer.setObjectName(QStringLiteral("RelayServer.deadline"));
        timer.setSingleShot(true); timer.setTimerType(Qt::PreciseTimer);
        heartbeat.setParent(q); heartbeat.setObjectName(QStringLiteral("RelayServer.heartbeat")); heartbeat.setInterval(500);
        QObject::connect(&timer, &QTimer::timeout, q, [this] {
            const QPointer<RelayServer> alive(q); sweep(); if (alive) schedule();
        });
        QObject::connect(&heartbeat, &QTimer::timeout, q, [this] {
            const QPointer<RelayServer> alive(q);
            for (auto *socket : sessions.keys()) {
                if (sessions.contains(socket) && !sessions.value(socket).closing) socket->ping();
                if (!alive) return;
            }
        });
    }
    void schedule() {
        if (!running) { timer.stop(); heartbeat.stop(); return; }
        const auto now = QDateTime::currentDateTimeUtc(); QDateTime next; bool liveSession = false;
        const auto include = [&](const QDateTime &value) {
            const auto deadline = value.isValid() ? value : now;
            if (!next.isValid() || deadline < next) next = deadline;
        };
        for (const auto &state : std::as_const(sessions)) {
            if (state.closing) continue;
            liveSession = true;
            include(state.principal.accountId.isEmpty() ? state.connected.addMSecs(7001) : state.principal.expiresAt);
        }
        for (const auto &value : std::as_const(routes)) include(value.expires);
        for (const auto &value : std::as_const(offers)) include(value.expires);
        for (const auto &value : std::as_const(pairs)) include(value.expires);
        if (liveSession) { if (!heartbeat.isActive()) heartbeat.start(); } else heartbeat.stop();
        if (!next.isValid()) { timer.stop(); return; }
        timer.start(int(std::clamp<qint64>(now.msecsTo(next), 0, (std::numeric_limits<int>::max)())));
    }
    bool active(WebSocket *s) const { return sessions.contains(s) && live(sessions.value(s).principal); }
    void pairing(WebSocket *s, const QString &id, const QString &status, QJsonObject data = {}) {
        data.insert("type", "pairing"); data.insert("id", id); data.insert("status", status); send(s, data);
    }
    void finishPair(const QString &id, const QString &status) {
        if (!pairs.contains(id)) return;
        const auto p = pairs.take(id); const QPointer<RelayServer> alive(q);
        if (p.host) pairing(p.host, p.hostRequest, status, {{"pairingId", id}, {"peerId", sessions.value(p.client).id}, {"name", sessions.value(p.client).name}});
        if (!alive) return;
        if (p.client) pairing(p.client, p.clientRequest, status, {{"pairingId", id}, {"peerId", sessions.value(p.host).id}, {"name", sessions.value(p.host).name}});
    }
    void cancelPairing(WebSocket *s, const QString &request = {}) {
        const QPointer<RelayServer> alive(q);
        for (const auto &hash : offers.keys()) {
            const auto o = offers.value(hash);
            if (o.host == s && (request.isEmpty() || o.request == request)) {
                offers.remove(hash); pairing(s, o.request, "cancelled");
                if (!alive) return;
            }
        }
        for (const auto &id : pairs.keys()) {
            const auto p = pairs.value(id);
            if ((p.host == s && (request.isEmpty() || p.hostRequest == request))
                || (p.client == s && (request.isEmpty() || p.clientRequest == request))) { finishPair(id, "cancelled"); if (!alive) return; }
        }
    }
    bool pairMessage(WebSocket *s, const QJsonObject &m) {
        const auto type = m.value("type").toString(), id = m.value("id").toString();
        if (!type.startsWith("pair-")) return false;
        if (type == "pair-confirm") {
            const auto key = m.value("pairingId").toString(); const auto p = pairs.value(key);
            if (!pairs.contains(key) || p.client != s) return true;
            if (p.expires <= QDateTime::currentDateTimeUtc() || !active(p.host) || !active(p.client)
                || target(s, sessions.value(p.host).id) != p.host) finishPair(key, "expired");
            else finishPair(key, "paired");
            return true;
        }
        if (!identifier(id)) { s->close(); return true; }
        if (type == "pair-cancel") { cancelPairing(s, id); return true; }
        auto &caller = sessions[s]; const auto now = QDateTime::currentDateTimeUtc();
        if (!caller.pairingWindow.isValid() || caller.pairingWindow.msecsTo(now) >= 30000) { caller.pairingWindow = now; caller.pairingAttempts = 0; }
        if (++caller.pairingAttempts > 6) { pairing(s, id, "error", {{"error", "pairing_rate_limited"}}); return true; }
        if (type == "pair-offer") {
            if (caller.descriptor.isEmpty()) { pairing(s, id, "error", {{"error", "host_required"}}); return true; }
            cancelPairing(s);
            QByteArray random(32, Qt::Uninitialized);
            for (qsizetype i = 0; i < random.size(); i += 4) { quint32 v = QRandomGenerator::system()->generate(); memcpy(random.data() + i, &v, 4); }
            const auto code = random.toHex(); const auto expires = qMin(now.addSecs(60), caller.principal.expiresAt);
            offers.insert(QCryptographicHash::hash(code, QCryptographicHash::Sha256), {s, id, expires});
            pairing(s, id, "offered", {{"code", QString::fromLatin1(code)}, {"peerId", caller.id}, {"name", caller.name}, {"expires", QString::number(expires.toMSecsSinceEpoch())}});
            return true;
        }
        if (type == "pair-claim") {
            const auto code = m.value("code").toString();
            const auto hash = QCryptographicHash::hash(code.toLatin1(), QCryptographicHash::Sha256);
            const auto offer = offers.value(hash); auto *host = offer.host.data();
            if (code.size() != 64 || !offers.contains(hash) || offer.expires <= now || !host || !active(host)
                || !caller.descriptor.isEmpty() || sessions.value(host).id != m.value("host").toString()
                || target(s, m.value("host").toString()) != host) {
                pairing(s, id, "error", {{"error", "pairing_invalid_or_expired"}}); return true;
            }
            cancelPairing(s); offers.remove(hash); // Consume before notifying either participant.
            const auto key = uuid(); const auto expires = qMin(now.addSecs(15), offer.expires);
            pairs.insert(key, {host, s, offer.request, id, expires});
            pairing(host, offer.request, "claimed", {{"pairingId", key}, {"peerId", caller.id}, {"name", caller.name}, {"expires", QString::number(expires.toMSecsSinceEpoch())}});
            pairing(s, id, "claimed", {{"pairingId", key}, {"peerId", sessions.value(host).id}, {"name", sessions.value(host).name}, {"expires", QString::number(expires.toMSecsSinceEpoch())}});
            return true;
        }
        s->close(); return true;
    }
    WebSocket *target(WebSocket *source, const QString &id) const {
        const auto caller = sessions.value(source);
        for (auto it = sessions.cbegin(); it != sessions.cend(); ++it)
            if (it.key() != source && it->id == id && live(it->principal) && !it->descriptor.isEmpty()
                && it->principal.accountId == caller.principal.accountId && it->service == caller.service) return it.key();
        return nullptr;
    }
    void directory(WebSocket *s) {
        if (!active(s) || sessions[s].id.isEmpty()) return;
        QJsonArray peers;
        for (auto it = sessions.cbegin(); it != sessions.cend(); ++it)
            if (it.key() != s && live(it->principal) && !it->descriptor.isEmpty()
                && it->principal.accountId == sessions[s].principal.accountId && it->service == sessions[s].service)
                peers.append(it->descriptor);
        send(s, {{"type", "peers"}, {"peers", peers}});
    }
    void changed() { const QPointer<RelayServer> alive(q); const auto all = sessions.keys(); for (auto *s : all) { if (sessions.contains(s)) directory(s); if (!alive) return; } }
    void remove(WebSocket *s) {
        const QPointer<RelayServer> alive(q);
        cancelPairing(s);
        if (!alive) return;
        sessions.remove(s);
        for (const auto &key : routes.keys()) {
            const auto r = routes.value(key);
            if (r.client == s || r.host == s) {
                routes.remove(key);
                if (r.client && r.client != s) send(r.client, {{"type", "response"}, {"id", r.id}, {"result", protocol::error("host_offline")}});
                if (!alive) return;
            }
        }
        s->deleteLater(); changed(); if (alive) schedule();
    }
    void sweep() {
        const auto now = QDateTime::currentDateTimeUtc(); const QPointer<RelayServer> alive(q);
        for (const auto &hash : offers.keys()) {
            const auto o = offers.value(hash);
            if (!o.expires.isValid() || o.expires <= now || !active(o.host)) { offers.remove(hash); if (o.host) pairing(o.host, o.request, "expired"); if (!alive) return; }
        }
        for (const auto &id : pairs.keys()) {
            const auto p = pairs.value(id);
            if (!p.expires.isValid() || p.expires <= now || !active(p.host) || !active(p.client)) { finishPair(id, "expired"); if (!alive) return; }
        }
        for (auto *s : sessions.keys()) {
            if (!sessions.contains(s)) continue;
            const auto state = sessions.value(s); if (state.closing) continue;
            if ((!state.principal.accountId.isEmpty() && !live(state.principal))
                || (state.principal.accountId.isEmpty() && state.connected.msecsTo(now) > 7000)) {
                sessions[s].closing = true;
                s->close(1008, "Authentication expired");
                if (!alive) return;
            }
        }
        for (const auto &id : routes.keys()) if (!routes.value(id).expires.isValid() || routes.value(id).expires <= now) {
            const auto r = routes.take(id);
            if (r.client) send(r.client, {{"type", "response"}, {"id", r.id}, {"result", protocol::error("timeout")}});
            if (!alive) return;
        }
    }
    void message(WebSocket *s, const QJsonObject &m) {
        if (!sessions.contains(s)) return;
        const QPointer<RelayServer> alive(q);
        const auto reschedule = qScopeGuard([this, alive] { if (alive) schedule(); });
        const auto type = m.value("type").toString();
        if (type == "auth") {
            auto &session = sessions[s];
            const auto credential = m.value("credential").toString().toUtf8();
            if (session.authenticating || credential.isEmpty() || credential.size() > 16384 || (!auth && !deviceAuth)) { s->close(); return; }
            session.authenticating = true;
            const QPointer<RelayServer> owner(q); const QPointer<WebSocket> socket(s);
            // Every completion copy belongs to one attempt on the owner
            // thread. A late duplicate cannot alter a later attempt.
            const auto delivered = std::make_shared<bool>(false);
            const auto complete = [this, owner, socket, delivered](Principal p, const QString &device) {
                if (std::exchange(*delivered, true) || !owner || !socket || !sessions.contains(socket)) return;
                auto &state = sessions[socket]; state.authenticating = false;
                if (!live(p) || (!state.principal.accountId.isEmpty() && p.accountId != state.principal.accountId)
                    || (deviceAuth && (!identifier(device) || (!state.verifiedDevice.isEmpty() && state.verifiedDevice != device)
                        || (!state.id.isEmpty() && state.id != device)))) {
                    cancelPairing(socket); if (!owner || !socket || !sessions.contains(socket)) return;
                    sessions[socket].principal = {}; sessions[socket].closing = true;
                    send(socket, {{"type", "error"}, {"error", "unauthenticated"}}); if (socket) socket->close(); if (owner) schedule(); return;
                }
                // Limit even custom verifiers to a one-minute revocation window.
                p.expiresAt = qMin(p.expiresAt, QDateTime::currentDateTimeUtc().addSecs(60));
                state.principal = p; state.verifiedDevice = device;
                QJsonObject result{{"type", "authenticated"}, {"accountId", p.accountId}};
                if (deviceAuth) { result.insert("deviceBound", true); result.insert("deviceId", device); }
                send(socket, result);
                if (owner) schedule();
            };
            try {
                if (const auto verify = deviceAuth) {
                    (*verify)(credential, [complete](DevicePrincipal result) { complete(result.account, result.deviceId); });
                } else {
                    const auto verifyAccount = auth;
                    (*verifyAccount)(credential, [complete](Principal result) { complete(result, {}); });
                }
            } catch (...) {
                // A failure before a result follows the normal rejection path.
                complete({}, {});
            }
            return;
        }
        if (!active(s)) { s->close(1008, "Authentication required"); return; }
        if (type == "register") {
            const auto id = m.value("peerId").toString(), service = m.value("service").toString();
            const bool wantsHost = m.value("host").toBool();
            if (!identifier(id) || !identifier(service) || m.value("name").toString().size() > 128
                || QJsonDocument(m.value("metadata").toObject()).toJson().size() > 8192) { s->close(); return; }
            if (deviceAuth && sessions[s].verifiedDevice != id) {
                send(s, {{"type", "error"}, {"error", "peer_identity_mismatch"}}); s->close(); return;
            }
            for (auto it = sessions.cbegin(); it != sessions.cend(); ++it)
                if (it.key() != s && it->principal.accountId == sessions[s].principal.accountId && it->id == id && it->service == service) {
                    // A device-verified non-host has no directory entry and
                    // replies are routed to its socket, so concurrent apps on
                    // that device can share the authenticated device ID.
                    // A host ID must remain unique, including on promotion;
                    // account-only relays retain their existing exclusivity.
                    if (!deviceAuth || wantsHost || !it->descriptor.isEmpty()) {
                        send(s, {{"type", "error"}, {"error", "duplicate_peer"}}); s->close(); return;
                    }
                }
            auto &state = sessions[s];
            if ((!state.id.isEmpty() && state.id != id) || (!state.service.isEmpty() && state.service != service)) { s->close(); return; }
            state.id = id; state.service = service; state.name = m.value("name").toString();
            QJsonArray urls;
            const auto fp = m.value("fingerprint").toString();
            for (const auto &value : m.value("localUrls").toArray()) {
                const QUrl url(value.toString());
                if (urls.size() < 16 && endpoint(url, "wss", "ws") && bool(Address::parse(url.host().toStdString()))
                    && (url.scheme() == "ws" || QRegularExpression("\\A[a-f0-9]{64}\\z").match(fp).hasMatch())) urls.append(url.toString());
            }
            const bool wasHost = !state.descriptor.isEmpty();
            state.descriptor = wantsHost ? QJsonObject{{"peerId", id}, {"name", m.value("name")},
                {"service", service}, {"metadata", m.value("metadata")}, {"localUrls", urls}, {"fingerprint", fp}} : QJsonObject();
            if (wasHost && state.descriptor.isEmpty()) cancelPairing(s);
            send(s, {{"type", "registered"}}); changed(); return;
        }
        if (sessions[s].id.isEmpty()) { s->close(); return; }
        if (pairMessage(s, m)) return;
        if (type == "list") { directory(s); return; }
        if (type == "connect") {
            const auto id = m.value("peerId").toString(); auto *host = target(s, id);
            if (!host) { send(s, {{"type", "connect"}, {"peerId", id}, {"error", "host_unavailable"}}); return; }
            QByteArray random(32, Qt::Uninitialized);
            for (qsizetype i = 0; i < random.size(); i += 4) { quint32 value = QRandomGenerator::system()->generate(); memcpy(random.data() + i, &value, 4); }
            const auto ticket = QString::fromLatin1(random.toHex());
            const auto expiry = qMin(sessions[s].principal.expiresAt, sessions[host].principal.expiresAt).toMSecsSinceEpoch();
            send(host, {{"type", "ticket"}, {"ticket", ticket}, {"peerId", sessions[s].id}, {"expires", QString::number(expiry)}});
            send(s, {{"type", "connect"}, {"peerId", id}, {"ticket", ticket}, {"descriptor", sessions[host].descriptor}, {"expires", QString::number(expiry)}});
            return;
        }
        if (type == "request") {
            const auto id = m.value("id").toString(); auto *host = target(s, m.value("peerId").toString());
            if (!identifier(id) || !m.value("payload").isObject()) { s->close(); return; }
            const auto requested = m.value("timeoutMs");
            const auto lifetime = requested.isUndefined() ? qint64(LegacyRelayRequestLifetimeMs) : requested.toInteger(-1);
            if (lifetime < 1 || lifetime > MaximumRelayRequestLifetimeMs) {
                s->close(1002, "Invalid request deadline"); return;
            }
            int count = 0; for (const auto &r : routes) if (r.client == s) ++count;
            if (!host || count >= 32 || routes.size() >= 1024) {
                send(s, {{"type", "response"}, {"id", id}, {"result", protocol::error(host ? "busy" : "host_unavailable")}}); return;
            }
            const auto route = uuid();
            routes.insert(route, {s, host, id, QDateTime::currentDateTimeUtc().addMSecs(lifetime)});
            send(host, {{"type", "request"}, {"id", route}, {"peerId", sessions[s].id}, {"payload", m.value("payload")}}); return;
        }
        if (type == "response") {
            const auto key = m.value("id").toString();
            if (!routes.contains(key) || routes.value(key).host != s) return;
            const auto r = routes.take(key);
            if (r.client && active(r.client)) send(r.client, {{"type", "response"}, {"id", r.id}, {"result", m.value("result")}});
            return;
        }
        s->close(1002, "Invalid message");
    }
};
RelayServer::RelayServer(Authenticator auth, QObject *parent) : QObject(parent), d(std::make_unique<Private>(this, std::move(auth))) {}
RelayServer::RelayServer(DeviceAuthenticator auth, DeviceBinding, QObject *parent)
    : QObject(parent), d(std::make_unique<Private>(this, Authenticator{})) {
    if (auth) d->deviceAuth = std::make_shared<DeviceAuthenticator>(std::move(auth));
}
RelayServer::~RelayServer() { stop(); }
bool RelayServer::listen(const Address &address, quint16 port, const TlsConfiguration &tls) {
    stop(); d->error.clear();
    if (!d->auth && !d->deviceAuth) { d->error = "An account authenticator is required."; return false; }
    d->server = listener(address, port, tls, d->error); if (!d->server) return false;
    d->running = true;
    connect(d->server.get(), &WebSocketServer::newConnection, this, [this] {
        while (d->server->hasPendingConnections()) {
            auto *s = d->server->nextPendingConnection(); s->setParent(this);
            if (d->sessions.size() >= 128) { s->close(); s->deleteLater(); continue; }
            d->sessions.insert(s, {});
            d->schedule();
            connect(s, &WebSocket::textMessageReceived, this, [this, s](const QString &m) { d->message(s, parse(m)); });
            connect(s, &WebSocket::binaryMessageReceived, s, [s] { s->close(); });
            connect(s, &WebSocket::disconnected, this, [this, s] { d->remove(s); });
        }
    }); return true;
}
void RelayServer::stop() {
    d->running = false; d->timer.stop(); d->heartbeat.stop(); d->server.reset();
    const auto sockets = d->sessions.keys(); d->sessions.clear(); d->routes.clear(); d->offers.clear(); d->pairs.clear();
    for (auto *s : sockets) { s->disconnect(this); s->abort(); delete s; }
}
quint16 RelayServer::port() const { return d->server ? d->server->serverPort() : 0; }
QString RelayServer::errorString() const { return d->error; }
}
