#include "../Transport/ConnectionStore.h"
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <string>
#include <map>
#include <cstdint>
#include <chrono>
#include <regex>
#include <memory>
#include <iiSDKCore/Core/Text/Uri.h>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "WebServer.h"
#include "Protocol.h"
#include <algorithm>
#include <limits>
#include <utility>

namespace iiWebServer {
using namespace protocol;
class RelayServer::Private {
public:
    struct Session {
        Principal principal;
        std::string id, service, name, verifiedDevice;
        ii::json::Object descriptor;
        bool authenticating = false, closing = false;
        std::int64_t connected = nowMillis();
        std::int64_t pairingWindow{};
        int pairingAttempts = 0;
    };
    struct Route { ii::runtime::Observed<WebSocket> client, host; std::string id; std::int64_t expires{}; };
    struct Offer { ii::runtime::Observed<WebSocket> host; std::string request; std::int64_t expires{}; };
    struct Pair { ii::runtime::Observed<WebSocket> host, client; std::string hostRequest, clientRequest; std::int64_t expires{}; };
    RelayServer *q;
    detail::ConnectionStore pool;
    // A provider may release its relay during a synchronous completion. Keep
    // the active callable alive without extending the relay's lifetime.
    std::shared_ptr<const Authenticator> auth;
    std::shared_ptr<const DeviceAuthenticator> deviceAuth;
    std::unique_ptr<WebSocketServer> server;
    std::map<WebSocket *, Session> sessions;
    std::map<std::string, Route> routes;
    std::map<std::string, Offer> offers; // Only SHA-256 hashes of QR codes are retained.
    std::map<std::string, Pair> pairs;
    ii::runtime::Alarm timer{q->callbacks.events}, heartbeat{q->callbacks.events};
    std::string error;
    bool running = false;
    explicit Private(RelayServer *owner, Authenticator a) : q(owner) {
        if (a) auth = std::make_shared<Authenticator>(std::move(a));
        timer.elapsed = [this] {
            const ii::runtime::Observed<RelayServer> alive(q); sweep(); if (alive) schedule();
        };
        heartbeat.elapsed = [this] {
            const ii::runtime::Observed<RelayServer> alive(q);
            for (auto *socket : sessionKeys(sessions)) {
                if (sessions.contains(socket) && !lookup(sessions, socket).closing) socket->ping();
                if (!alive) return;
            }
        };
    }
    void schedule() {
        if (!running) { timer.stop(); heartbeat.stop(); return; }
        const auto now = nowMillis(); std::int64_t next{}; bool liveSession = false;
        const auto include = [&](const std::int64_t &value) {
            const auto deadline = value ? value : now;
            if (!next || deadline < next) next = deadline;
        };
        for (const auto &[key, state] : sessions) {
            if (state.closing) continue;
            liveSession = true;
            include(state.principal.accountId.empty() ? (state.connected + std::int64_t(7001)) : state.principal.expiresAt);
        }
        for (const auto &[key, value] : routes) include(value.expires);
        for (const auto &[key, value] : offers) include(value.expires);
        for (const auto &[key, value] : pairs) include(value.expires);
        if (liveSession) { if (!heartbeat.active()) heartbeat.repeat(std::chrono::milliseconds(500)); } else heartbeat.stop();
        if (!next) { timer.stop(); return; }
        timer.once(std::chrono::milliseconds(int(std::clamp<std::int64_t>((next - now), 0, (std::numeric_limits<int>::max)()))));
    }
    bool active(WebSocket *s) const { return sessions.contains(s) && live(lookup(sessions, s).principal); }
    void pairing(WebSocket *s, const std::string &id, const std::string &status, ii::json::Object data = {}) {
        data.set("type", "pairing"); data.set("id", id); data.set("status", status); send(s, data);
    }
    void finishPair(const std::string &id, const std::string &status) {
        if (!pairs.contains(id)) return;
        const auto p = withdraw(pairs, id); const ii::runtime::Observed<RelayServer> alive(q);
        if (p.host) pairing(p.host.get(), p.hostRequest, status, {{"pairingId", id}, {"peerId", lookup(sessions, p.client.get()).id}, {"name", lookup(sessions, p.client.get()).name}});
        if (!alive) return;
        if (p.client) pairing(p.client.get(), p.clientRequest, status, {{"pairingId", id}, {"peerId", lookup(sessions, p.host.get()).id}, {"name", lookup(sessions, p.host.get()).name}});
    }
    void cancelPairing(WebSocket *s, const std::string &request = {}) {
        const ii::runtime::Observed<RelayServer> alive(q);
        for (const auto &hash : sessionKeys(offers)) {
            const auto o = lookup(offers, hash);
            if (o.host == s && (request.empty() || o.request == request)) {
                offers.erase(hash); pairing(s, o.request, "cancelled");
                if (!alive) return;
            }
        }
        for (const auto &id : sessionKeys(pairs)) {
            const auto p = lookup(pairs, id);
            if ((p.host == s && (request.empty() || p.hostRequest == request))
                || (p.client == s && (request.empty() || p.clientRequest == request))) { finishPair(id, "cancelled"); if (!alive) return; }
        }
    }
    bool pairMessage(WebSocket *s, const ii::json::Object &m) {
        const auto type = m.field("type").text(), id = m.field("id").text();
        if (!type.starts_with("pair-")) return false;
        if (type == "pair-confirm") {
            const auto key = m.field("pairingId").text(); const auto p = lookup(pairs, key);
            if (!pairs.contains(key) || p.client != s) return true;
            if (p.expires <= nowMillis() || !active(p.host.get()) || !active(p.client.get())
                || target(s, lookup(sessions, p.host.get()).id) != p.host) finishPair(key, "expired");
            else finishPair(key, "paired");
            return true;
        }
        if (!identifier(id)) { s->close(); return true; }
        if (type == "pair-cancel") { cancelPairing(s, id); return true; }
        auto &caller = sessions[s]; const auto now = nowMillis();
        if (!caller.pairingWindow || (now - caller.pairingWindow) >= 30000) { caller.pairingWindow = now; caller.pairingAttempts = 0; }
        if (++caller.pairingAttempts > 6) { pairing(s, id, "error", {{"error", "pairing_rate_limited"}}); return true; }
        if (type == "pair-offer") {
            if (caller.descriptor.empty()) { pairing(s, id, "error", {{"error", "host_required"}}); return true; }
            cancelPairing(s);
            const auto random = secretBytes();
            const auto code = ii::core::encode_hex(random); const auto expires = std::min((now + 1000 * std::int64_t(60)), caller.principal.expiresAt);
            offers[iiFileProvider::native::sha256(code)] = {s, id, expires};
            pairing(s, id, "offered", {{"code", std::string(code)}, {"peerId", caller.id}, {"name", caller.name}, {"expires", std::to_string(expires)}});
            return true;
        }
        if (type == "pair-claim") {
            const auto code = m.field("code").text();
            const auto hash = iiFileProvider::native::sha256(code);
            const auto offer = lookup(offers, hash); auto *host = offer.host.get();
            if (code.size() != 64 || !offers.contains(hash) || offer.expires <= now || !host || !active(host)
                || !caller.descriptor.empty() || lookup(sessions, host).id != m.field("host").text()
                || target(s, m.field("host").text()) != host) {
                pairing(s, id, "error", {{"error", "pairing_invalid_or_expired"}}); return true;
            }
            cancelPairing(s); offers.erase(hash); // Consume before notifying either participant.
            const auto key = uuid(); const auto expires = std::min((now + 1000 * std::int64_t(15)), offer.expires);
            pairs[key] = {host, s, offer.request, id, expires};
            pairing(host, offer.request, "claimed", {{"pairingId", key}, {"peerId", caller.id}, {"name", caller.name}, {"expires", std::to_string(expires)}});
            pairing(s, id, "claimed", {{"pairingId", key}, {"peerId", lookup(sessions, host).id}, {"name", lookup(sessions, host).name}, {"expires", std::to_string(expires)}});
            return true;
        }
        s->close(); return true;
    }
    WebSocket *target(WebSocket *source, const std::string &id) const {
        const auto caller = lookup(sessions, source);
        for (auto it = sessions.cbegin(); it != sessions.cend(); ++it)
            if (it->first != source && it->second.id == id && live(it->second.principal) && !it->second.descriptor.empty()
                && it->second.principal.accountId == caller.principal.accountId && it->second.service == caller.service) return it->first;
        return nullptr;
    }
    void directory(WebSocket *s) {
        if (!active(s) || sessions[s].id.empty()) return;
        ii::json::Array peers;
        for (auto it = sessions.cbegin(); it != sessions.cend(); ++it)
            if (it->first != s && live(it->second.principal) && !it->second.descriptor.empty()
                && it->second.principal.accountId == sessions[s].principal.accountId && it->second.service == sessions[s].service)
                peers.push_back(it->second.descriptor);
        send(s, {{"type", "peers"}, {"peers", peers}});
    }
    void changed() { const ii::runtime::Observed<RelayServer> alive(q); const auto all = sessionKeys(sessions); for (auto *s : all) { if (sessions.contains(s)) directory(s); if (!alive) return; } }
    void remove(WebSocket *s) {
        const ii::runtime::Observed<RelayServer> alive(q);
        cancelPairing(s);
        if (!alive) return;
        sessions.erase(s);
        for (const auto &key : sessionKeys(routes)) {
            const auto r = lookup(routes, key);
            if (r.client == s || r.host == s) {
                routes.erase(key);
                if (r.client && r.client != s) send(r.client.get(), {{"type", "response"}, {"id", r.id}, {"result", protocol::error("host_offline")}});
                if (!alive) return;
            }
        }
        auto retired = pool.retire(s); changed(); if (alive) schedule();
    }
    void sweep() {
        const auto now = nowMillis(); const ii::runtime::Observed<RelayServer> alive(q);
        for (const auto &hash : sessionKeys(offers)) {
            const auto o = lookup(offers, hash);
            if (!o.expires || o.expires <= now || !active(o.host.get())) { offers.erase(hash); if (o.host) pairing(o.host.get(), o.request, "expired"); if (!alive) return; }
        }
        for (const auto &id : sessionKeys(pairs)) {
            const auto p = lookup(pairs, id);
            if (!p.expires || p.expires <= now || !active(p.host.get()) || !active(p.client.get())) { finishPair(id, "expired"); if (!alive) return; }
        }
        for (auto *s : sessionKeys(sessions)) {
            if (!sessions.contains(s)) continue;
            const auto state = lookup(sessions, s); if (state.closing) continue;
            if ((!state.principal.accountId.empty() && !live(state.principal))
                || (state.principal.accountId.empty() && (now - state.connected) > 7000)) {
                sessions[s].closing = true;
                s->close(1008, "Authentication expired");
                if (!alive) return;
            }
        }
        for (const auto &id : sessionKeys(routes)) if (!lookup(routes, id).expires || lookup(routes, id).expires <= now) {
            const auto r = withdraw(routes, id);
            if (r.client) send(r.client.get(), {{"type", "response"}, {"id", r.id}, {"result", protocol::error("timeout")}});
            if (!alive) return;
        }
    }
    void message(WebSocket *s, const ii::json::Object &m) {
        if (!sessions.contains(s)) return;
        const ii::runtime::Observed<RelayServer> alive(q);
        // A handler may destroy the relay. Reschedule only a live owner.
        struct Reschedule final {
            ii::runtime::Observed<RelayServer> owner;
            ~Reschedule() { if (owner) owner->d->schedule(); }
        } reschedule{alive};
        const auto type = m.field("type").text();
        if (type == "auth") {
            auto &session = sessions[s];
            const auto credential = m.field("credential").text();
            if (session.authenticating || credential.empty() || credential.size() > 16384 || (!auth && !deviceAuth)) { s->close(); return; }
            session.authenticating = true;
            const ii::runtime::Observed<RelayServer> owner(q); const ii::runtime::Observed<WebSocket> socket(s);
            // Every completion copy belongs to one attempt on the owner
            // thread. A late duplicate cannot alter a later attempt.
            const auto delivered = std::make_shared<bool>(false);
            const auto complete = [this, owner, socket, delivered](Principal p, const std::string &device) {
                if (std::exchange(*delivered, true) || !owner || !socket || !sessions.contains(socket.get())) return;
                auto &state = sessions[socket.get()]; state.authenticating = false;
                if (!live(p) || (!state.principal.accountId.empty() && p.accountId != state.principal.accountId)
                    || (deviceAuth && (!identifier(device) || (!state.verifiedDevice.empty() && state.verifiedDevice != device)
                        || (!state.id.empty() && state.id != device)))) {
                    cancelPairing(socket.get()); if (!owner || !socket || !sessions.contains(socket.get())) return;
                    sessions[socket.get()].principal = {}; sessions[socket.get()].closing = true;
                    send(socket.get(), {{"type", "error"}, {"error", "unauthenticated"}}); if (socket) socket->close(); if (owner) schedule(); return;
                }
                // Limit even custom verifiers to a one-minute revocation window.
                p.expiresAt = std::min(p.expiresAt, (nowMillis() + 1000 * std::int64_t(60)));
                state.principal = p; state.verifiedDevice = device;
                ii::json::Object result{{"type", "authenticated"}, {"accountId", p.accountId}};
                if (deviceAuth) { result.set("deviceBound", true); result.set("deviceId", device); }
                send(socket.get(), result);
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
            const auto id = m.field("peerId").text(), service = m.field("service").text();
            const bool wantsHost = m.field("host").flag();
            if (!identifier(id) || !identifier(service) || m.field("name").text().size() > 128
                || ii::json::serialize(m.field("metadata").object()).size() > 8192) { s->close(); return; }
            if (deviceAuth && sessions[s].verifiedDevice != id) {
                send(s, {{"type", "error"}, {"error", "peer_identity_mismatch"}}); s->close(); return;
            }
            for (auto it = sessions.cbegin(); it != sessions.cend(); ++it)
                if (it->first != s && it->second.principal.accountId == sessions[s].principal.accountId && it->second.id == id && it->second.service == service) {
                    // A device-verified non-host has no directory entry and
                    // replies are routed to its socket, so concurrent apps on
                    // that device can share the authenticated device ID.
                    // A host ID must remain unique, including on promotion;
                    // account-only relays retain their existing exclusivity.
                    if (!deviceAuth || wantsHost || !it->second.descriptor.empty()) {
                        send(s, {{"type", "error"}, {"error", "duplicate_peer"}}); s->close(); return;
                    }
                }
            auto &state = sessions[s];
            if ((!state.id.empty() && state.id != id) || (!state.service.empty() && state.service != service)) { s->close(); return; }
            state.id = id; state.service = service; state.name = m.field("name").text();
            ii::json::Array urls;
            const auto fp = m.field("fingerprint").text();
            for (const auto &value : m.field("localUrls").array()) {
                const auto url = value.text();
                if (urls.size() < 16 && endpoint(url, "wss", "ws") && bool(Address::parse(ii::core::parse_uri(url)->host))
                    && (ii::core::parse_uri(url)->scheme == "ws" || std::regex_search(fp, std::regex("^[a-f0-9]{64}$")))) urls.push_back(url);
            }
            const bool wasHost = !state.descriptor.empty();
            state.descriptor = wantsHost ? ii::json::Object{{"peerId", id}, {"name", m.field("name")},
                {"service", service}, {"metadata", m.field("metadata")}, {"localUrls", urls}, {"fingerprint", fp}} : ii::json::Object();
            if (wasHost && state.descriptor.empty()) cancelPairing(s);
            send(s, {{"type", "registered"}}); changed(); return;
        }
        if (sessions[s].id.empty()) { s->close(); return; }
        if (pairMessage(s, m)) return;
        if (type == "list") { directory(s); return; }
        if (type == "connect") {
            const auto id = m.field("peerId").text(); auto *host = target(s, id);
            if (!host) { send(s, {{"type", "connect"}, {"peerId", id}, {"error", "host_unavailable"}}); return; }
            const auto random = secretBytes();
            const auto ticket = std::string(ii::core::encode_hex(random));
            const auto expiry = std::min(sessions[s].principal.expiresAt, sessions[host].principal.expiresAt);
            send(host, {{"type", "ticket"}, {"ticket", ticket}, {"peerId", sessions[s].id}, {"expires", std::to_string(expiry)}});
            send(s, {{"type", "connect"}, {"peerId", id}, {"ticket", ticket}, {"descriptor", sessions[host].descriptor}, {"expires", std::to_string(expiry)}});
            return;
        }
        if (type == "request") {
            const auto id = m.field("id").text(); auto *host = target(s, m.field("peerId").text());
            if (!identifier(id) || !m.field("payload").is_object()) { s->close(); return; }
            const auto requested = m.field("timeoutMs");
            const auto lifetime = requested.missing() ? std::int64_t(LegacyRelayRequestLifetimeMs) : requested.integer(-1);
            if (lifetime < 1 || lifetime > MaximumRelayRequestLifetimeMs) {
                s->close(1002, "Invalid request deadline"); return;
            }
            int count = 0; for (const auto &[routeId, r] : routes) if (r.client == s) ++count;
            if (!host || count >= 32 || routes.size() >= 1024) {
                send(s, {{"type", "response"}, {"id", id}, {"result", protocol::error(host ? "busy" : "host_unavailable")}}); return;
            }
            const auto route = uuid();
            routes[route] = {s, host, id, (nowMillis() + std::int64_t(lifetime))};
            send(host, {{"type", "request"}, {"id", route}, {"peerId", sessions[s].id}, {"payload", m.field("payload")}}); return;
        }
        if (type == "response") {
            const auto key = m.field("id").text();
            if (!routes.contains(key) || lookup(routes, key).host != s) return;
            const auto r = withdraw(routes, key);
            if (r.client && active(r.client.get())) send(r.client.get(), {{"type", "response"}, {"id", r.id}, {"result", m.field("result")}});
            return;
        }
        s->close(1002, "Invalid message");
    }
};
RelayServer::RelayServer(Authenticator auth, ii::runtime::EventLoop& events) : callbacks(events), d(std::make_unique<Private>(this, std::move(auth))) {}
RelayServer::RelayServer(DeviceAuthenticator auth, DeviceBinding, ii::runtime::EventLoop& events)
    : callbacks(events), d(std::make_unique<Private>(this, Authenticator{})) {
    if (auth) d->deviceAuth = std::make_shared<DeviceAuthenticator>(std::move(auth));
}
RelayServer::~RelayServer() { stop(); }
bool RelayServer::listen(const Address &address, std::uint16_t port, const TlsConfiguration &tls) {
    stop(); d->error.clear();
    if (!d->auth && !d->deviceAuth) { d->error = "An account authenticator is required."; return false; }
    d->server = listener(callbacks.events, address, port, tls, d->error); if (!d->server) return false;
    d->running = true;
    d->server.get()->newConnection.subscribe(callbacks, [this] {
        while (d->server->hasPendingConnections()) {
            auto *s = d->pool.adopt(d->server->nextPendingConnection());
            if (d->sessions.size() >= 128) { s->close(); d->pool.retire(s); continue; }
            d->sessions[s] = {};
            d->schedule();
            s->textMessageReceived.subscribe(callbacks, [this, s](const std::string &m) { d->message(s, parse(m)); });
            s->binaryMessageReceived.subscribe(s->callbacks, [s] { s->close(); });
            s->disconnected.subscribe(callbacks, [this, s] { d->remove(s); });
        }
    }); return true;
}
void RelayServer::stop() {
    d->running = false; d->timer.stop(); d->heartbeat.stop(); d->server.reset();
    const auto sockets = sessionKeys(d->sessions); d->sessions.clear(); d->routes.clear(); d->offers.clear(); d->pairs.clear();
    for (auto *s : sockets) { s->detachReceiver(callbacks); s->abort(); d->pool.retire(s); }
}
std::uint16_t RelayServer::port() const { return d->server ? d->server->serverPort() : 0; }
std::string RelayServer::errorString() const { return d->error; }
std::optional<std::chrono::milliseconds> RelayServer::nextDeadline() const {
    if (!d->timer.active()) return {};
    return d->timer.remaining();
}
bool RelayServer::heartbeatScheduled() const { return d->heartbeat.active(); }

}
