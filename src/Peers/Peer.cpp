#include "../Transport/ConnectionStore.h"
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <string_view>
#include <vector>
#include <map>
#include <set>
#include <cstdint>
#include <chrono>
#include <memory>
#include <iiSDKCore/Core/Text/Uri.h>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "../Transport/Notification.h"
#include "WebServer.h"
#include "Protocol.h"
#include <algorithm>
#include <limits>
#include <utility>

namespace iiWebServer {
using namespace protocol;
class Peer::Private {
public:
    struct Pending { std::string peer; ii::json::Object payload; std::string transport; ii::runtime::Observed<WebSocket> socket; std::int64_t deadline{}; };
    struct Ticket { std::string peer; std::int64_t expires{}; };
    struct Link { std::string peer, ticket, fingerprint; std::int64_t expires{}, deadline{}; bool outgoing = false, authenticated = false; };
    struct Attempt { std::vector<std::string> urls; std::string ticket, fingerprint; std::int64_t expires{}; };
    Peer *q;
    detail::ConnectionStore pool;
    PeerOptions options;
    // A request may synchronously stop or replace its own host. Retain the
    // original handler only for the duration of the active invocation.
    std::shared_ptr<const RequestHandler> handler;
    WebSocket relay{q->callbacks.events};
    std::unique_ptr<WebSocketServer> server;
    std::map<std::string, Pending> requests;
    std::map<std::string, Ticket> tickets;
    std::map<WebSocket *, Link> links;
    std::map<std::string, ii::runtime::Observed<WebSocket>> outbound;
    std::map<std::string, Attempt> attempts;
    std::set<std::string> connecting;
    ii::runtime::Alarm timer{q->callbacks.events}, retry{q->callbacks.events}, authTimer{q->callbacks.events};
    ii::json::Array directory;
    std::string account, error;
    bool running = false, ready = false, fatal = false, requireBoundDevice = false, retiring = false;
    // Changes whenever a caller replaces or stops the transport. Direct
    // notification handlers may reenter, so an older operation must not
    // resume cleanup or install its options over the newer one.
    std::uint64_t lifecycleRevision = 0;
    int backoff = 1000;
    explicit Private(Peer *owner) : q(owner) {

        timer.elapsed = [this] {
            const ii::runtime::Observed<Peer> alive(q); sweep(); if (alive) schedule();
        };
        retry.elapsed = [this] { openRelay(); };
        authTimer.elapsed = [this] { authenticate(); };
        relay.connected.subscribe(q->callbacks, [this] {
            if (!running) return;
            authTimer.repeat(std::chrono::seconds(30));
            authenticate();
        });
        relay.errorOccurred.subscribe(q->callbacks, [this] {
            if (!running) return;
            const ii::runtime::Observed<Peer> alive(q);
            const auto revision = lifecycleRevision;
            if (error.empty()) error = relay.errorString(); detail::notifyReceiver([&] { q->stateChanged.publish(); });
            if (alive && revision == lifecycleRevision) scheduleReconnect();
        });
        relay.disconnected.subscribe(q->callbacks, [this] {
            // Explicit stop owns its terminal completions. Do not reenter it
            // through a synchronous disconnect from the retiring transport.
            if (!running) return;
            const ii::runtime::Observed<Peer> alive(q);
            const auto revision = lifecycleRevision;
            authTimer.stop(); ready = false; directory = {}; account.clear();
            resetLocal();
            for (const auto &id : sessionKeys(requests)) {
                finish(id, protocol::error("connection_lost"));
                if (!alive || revision != lifecycleRevision) return;
            }
            detail::notifyReceiver([&] { q->stateChanged.publish(); }); if (!alive || revision != lifecycleRevision) return;
            detail::notifyReceiver([&] { q->peersChanged.publish(); }); if (alive && revision == lifecycleRevision) scheduleReconnect();
        });
        relay.textMessageReceived.subscribe(q->callbacks, [this](const std::string &m) { message(parse(m)); });
    }
    void schedule() {
        if (!running) { timer.stop(); return; }
        const auto now = nowMillis(); std::int64_t next{};
        const auto include = [&](const std::int64_t &value) {
            const auto deadline = value ? value : now;
            if (!next || deadline < next) next = deadline;
        };
        for (const auto &[key, request] : requests) include(request.deadline);
        for (const auto &[key, ticket] : tickets) include(ticket.expires);
        for (const auto &[key, link] : links) include(link.authenticated ? link.expires : link.deadline);
        if (!next) { timer.stop(); return; }
        timer.once(std::chrono::milliseconds(int(std::clamp<std::int64_t>((next - now), 0, (std::numeric_limits<int>::max)()))));
    }
    void scheduleReconnect() {
        if (running && !fatal && !retry.active()) { retry.once(std::chrono::milliseconds(backoff)); backoff = std::min(backoff * 2, 30000); }
    }
    void openRelay() {
        if (!running) return;
        relay.setTlsConfiguration(options.relayTls);
        relay.open(options.relayUrl);
    }
    void authenticate() { send(&relay, {{"type", "auth"}, {"credential", std::string(options.credential)}}); }
    void resetLocal() {
        const auto sockets = sessionKeys(links); links.clear(); outbound.clear(); attempts.clear(); connecting.clear(); tickets.clear();
        schedule();
        for (auto *s : sockets) { s->detachReceiver(q->callbacks); s->abort(); auto retired = pool.retire(s); }
    }
    void finish(const std::string &id, const ii::json::Object &result) {
        if (!requests.contains(id)) return;
        const auto request = withdraw(requests, id);
        schedule();
        detail::notifyReceiver([&] { q->completed.publish(id, result, request.transport); });
    }
    void remote(const std::string &peer) {
        connecting.erase(peer); attempts.erase(peer);
        const ii::runtime::Observed<Peer> alive(q);
        const auto revision = lifecycleRevision;
        for (const auto &id : sessionKeys(requests)) {
            if (!alive || revision != lifecycleRevision) return;
            if (!requests.contains(id)) continue;
            auto &r = requests[id]; if (r.peer != peer || !r.transport.empty()) continue;
            const auto remaining = (r.deadline - nowMillis());
            if (remaining <= 0) { finish(id, protocol::error("timeout")); if (!alive) return; continue; }
            r.transport = "remote";
            // Account for time already spent finding or connecting to the
            // host. The client still enforces its own end-to-end deadline.
            const auto lifetime = int(std::min(remaining, std::int64_t(MaximumRelayRequestLifetimeMs)));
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
        connecting.erase(peer); attempts.erase(peer);
        const ii::runtime::Observed<Peer> alive(q);
        const auto revision = lifecycleRevision;
        for (const auto &id : sessionKeys(requests)) {
            if (!alive || revision != lifecycleRevision || !links.contains(socket)) return;
            if (!requests.contains(id)) continue;
            auto &r = requests[id]; if (r.peer != peer || !r.transport.empty()) continue;
            r.transport = "local"; r.socket = socket;
            if (!send(socket, {{"type", "request"}, {"id", id}, {"payload", r.payload}})) {
                if (!alive || revision != lifecycleRevision) return;
                finish(id, protocol::error("connection_lost"));
            }
        }
    }
    void startRequest(const std::string &id) {
        if (!requests.contains(id)) return;
        const auto peer = requests[id].peer;
        if (!ready) { finish(id, protocol::error("not_connected")); return; }
        bool exists = false; for (const auto &entry : directory) if (entry.object().field("peerId") == peer) exists = true;
        if (!exists) { finish(id, protocol::error("host_unavailable")); return; }
        auto *socket = lookup(outbound, peer).get();
        if (socket && links.contains(socket) && links[socket].authenticated && links[socket].expires > nowMillis()) { local(socket); return; }
        if (!options.localEnabled) { remote(peer); return; }
        if (!connecting.contains(peer)) {
            connecting.insert(peer);
            send(&relay, {{"type", "connect"}, {"peerId", peer}});
        }
    }
    bool onLink(const std::string &url) const {
        const auto address = Address::parse(ii::core::parse_uri(url)->host);
        if (!address || address->is_multicast() || address->is_unspecified() || address->string() == "255.255.255.255") return false;
        if (address->is_loopback()) return loopback(ii::core::parse_uri(options.relayUrl)->host);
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
    void nextLocal(const std::string &peer) {
        if (!running || !ready || !connecting.contains(peer)) return;
        auto &a = attempts[peer];
        if (a.urls.empty() || a.expires <= nowMillis()) { remote(peer); return; }
        const auto url = std::move(a.urls.front()); a.urls.erase(a.urls.begin());
        auto *s = pool.adopt(std::make_unique<WebSocket>(q->callbacks.events));
        links[s] = {peer, a.ticket, a.fingerprint, a.expires, (nowMillis() + std::int64_t(options.localTimeoutMs)), true, false};
        schedule();
        outbound[peer] = s;
        if (ii::core::parse_uri(url)->scheme == "wss") {
            TlsConfiguration tls;
            if (!pinCertificate(tls, a.fingerprint)) { lost(s); return; }
            s->setTlsConfiguration(std::move(tls));
        }
        s->connected.subscribe(q->callbacks, [this, s, url] {
            if (!links.contains(s)) return;
            if (ii::core::parse_uri(url)->scheme == "wss" && s->peerCertificateFingerprint() != links[s].fingerprint) { s->abort(); return; }
            send(s, {{"type", "hello"}, {"ticket", links[s].ticket}});
        });
        attach(s);
        s->errorOccurred.subscribe(q->callbacks, [this, s] { lost(s); });
        s->open(url);
    }
    void lost(WebSocket *s) {
        if (!links.contains(s)) return;
        const auto l = withdraw(links, s);
        schedule();
        if (lookup(outbound, l.peer) == s) outbound.erase(l.peer);
        s->detachReceiver(q->callbacks); s->abort(); auto retired = pool.retire(s);
        const ii::runtime::Observed<Peer> alive(q);
        const auto revision = lifecycleRevision;
        for (const auto &id : sessionKeys(requests)) if (lookup(requests, id).socket == s) {
            finish(id, protocol::error("connection_lost"));
            if (!alive || revision != lifecycleRevision) return;
        }
        if (l.outgoing && !l.authenticated) q->callbacks.defer([this, revision, peer = l.peer] {
            if (revision == lifecycleRevision && running) nextLocal(peer);
        });
    }
    ii::json::Object handle(std::string peer, const ii::json::Object &payload) {
        if (!ready || !options.hostFiles || !handler) return protocol::error("not_hosting");
        const auto current = handler;
        try { return (*current)(peer, payload); } catch (...) { return protocol::error("host_error"); }
    }
    void attach(WebSocket *s) {
        s->disconnected.subscribe(q->callbacks, [this, s] { lost(s); });
        s->binaryMessageReceived.subscribe(s->callbacks, [s] { s->close(); });
        s->textMessageReceived.subscribe(q->callbacks, [this, s](const std::string &text) {
            if (!links.contains(s)) return;
            auto &l = links[s]; const auto m = parse(text); const auto type = m.field("type").text();
            if (!l.authenticated) {
                if (l.outgoing && type == "hello" && m.field("ok").flag()) { l.authenticated = true; schedule(); local(s); return; }
                const auto ticket = m.field("ticket").text();
                if (!l.outgoing && type == "hello" && ready && tickets.contains(ticket) && tickets[ticket].expires > nowMillis()) {
                    const auto t = withdraw(tickets, ticket); l.peer = t.peer; l.expires = t.expires; l.authenticated = true; schedule();
                    send(s, {{"type", "hello"}, {"ok", true}}); return;
                }
                s->close(1008, "Ticket required"); return;
            }
            if (!ready || l.expires <= nowMillis()) { s->close(); return; }
            if (type == "request" && !l.outgoing && identifier(m.field("id").text()) && m.field("payload").is_object()) {
                const ii::runtime::Observed<Peer> alive(q);
                const auto revision = lifecycleRevision;
                const auto result = handle(l.peer, m.field("payload").object());
                if (!alive || revision != lifecycleRevision || !links.contains(s)) return;
                send(s, {{"type", "response"}, {"id", m.field("id")}, {"result", result}}); return;
            }
            const auto id = m.field("id").text();
            if (type == "response" && l.outgoing && requests.contains(id) && requests[id].socket == s) { finish(id, m.field("result").object()); return; }
            s->close(1002, "Invalid local message");
        });
    }
    ii::json::Array localUrls() const {
        ii::json::Array result; if (!server) return result;
        auto addresses = options.localAddresses;
        if (addresses.empty()) {
            if (options.listenAddress.is_loopback()) addresses.push_back(std::string(options.listenAddress.string()));
            else for (const auto &entry : ii::network::interfaces())
                if (!entry.loopback && entry.family == ii::network::AddressFamily::ipv4) addresses.push_back(std::string(entry.address));
        }
        for (const auto &address : addresses) {
            const auto host = address.contains(':') ? "[" + address + "]" : address;
            result.push_back(std::string(hasIdentity(options.localTls) ? "wss://" : "ws://") + host + ":" + std::to_string(server->serverPort()));
        }
        return result;
    }
    void message(const ii::json::Object &m) {
        const auto type = m.field("type").text();
        if (type == "authenticated") {
            if (requireBoundDevice && (m.field("deviceBound") != true || m.field("deviceId").text() != options.peerId)) {
                const ii::runtime::Observed<Peer> alive(q);
                error = "device_binding_required"; fatal = true; relay.close(); if (alive) detail::notifyReceiver([&] { q->stateChanged.publish(); }); return;
            }
            account = m.field("accountId").text();
            send(&relay, {{"type", "register"}, {"peerId", options.peerId}, {"name", options.name},
                {"service", options.service}, {"host", options.hostFiles}, {"metadata", options.metadata}, {"localUrls", localUrls()},
                {"fingerprint", certificateFingerprint(options.localTls)}}); return;
        }
        if (type == "registered") { ready = true; backoff = 1000; error.clear(); detail::notifyReceiver([&] { q->stateChanged.publish(); }); return; }
        if (type == "error") {
            error = m.field("error").text();
            // The managed relay deliberately reports both a revoked session
            // and an unavailable account verifier as unauthenticated. Keep
            // access closed, but let the existing bounded reconnect backoff
            // recover when the authority becomes available again. Explicit
            // binding and other protocol errors remain terminal.
            fatal = !(requireBoundDevice && error == std::string_view("unauthenticated"));
            detail::notifyReceiver([&] { q->stateChanged.publish(); }); return;
        }
        if (!ready) return;
        if (type == "pairing") { detail::notifyReceiver([&] { q->pairingEvent.publish(m); }); return; }
        if (type == "peers") {
            directory = m.field("peers").array();
            std::set<std::string> active; for (const auto &entry : directory) active.insert(entry.object().field("peerId").text());
            const ii::runtime::Observed<Peer> alive(q);
            const auto revision = lifecycleRevision;
            for (auto *s : sessionKeys(links)) {
                if (links.contains(s) && !active.contains(links[s].peer) && links[s].outgoing) lost(s);
                if (!alive || revision != lifecycleRevision) return;
            }
            detail::notifyReceiver([&] { q->peersChanged.publish(); }); return;
        }
        if (type == "ticket") {
            if (tickets.size() >= 128) return;
            tickets[m.field("ticket").text()] = {m.field("peerId").text(), ii::core::parse_integer<std::int64_t>(m.field("expires").text()).value_or(0)}; schedule(); return;
        }
        if (type == "connect") {
            const auto peer = m.field("peerId").text(); if (!connecting.contains(peer)) return;
            const auto info = m.field("descriptor").object(); std::vector<std::string> urls;
            for (const auto &value : info.field("localUrls").array()) {
                const auto url = value.text(); if (endpoint(url, "wss", "ws") && onLink(url)) urls.push_back(url);
            }
            attempts[peer] = {urls, m.field("ticket").text(), info.field("fingerprint").text(),
                ii::core::parse_integer<std::int64_t>(m.field("expires").text()).value_or(0)};
            nextLocal(peer); return;
        }
        if (type == "request") {
            const ii::runtime::Observed<Peer> alive(q);
            const auto revision = lifecycleRevision;
            const auto result = handle(m.field("peerId").text(), m.field("payload").object());
            if (!alive || revision != lifecycleRevision || !ready) return;
            send(&relay, {{"type", "response"}, {"id", m.field("id")}, {"result", result}}); return;
        }
        const auto id = m.field("id").text();
        if (type == "response" && requests.contains(id) && requests[id].transport == "remote") finish(id, m.field("result").object());
    }
    void sweep() {
        const auto now = nowMillis(); const ii::runtime::Observed<Peer> alive(q);
        const auto revision = lifecycleRevision;
        for (const auto &id : sessionKeys(requests)) {
            const auto deadline = lookup(requests, id).deadline;
            if (!deadline || deadline <= now) finish(id, protocol::error("timeout"));
            if (!alive || revision != lifecycleRevision) return;
        }
        for (const auto &ticket : sessionKeys(tickets)) if (!tickets[ticket].expires || tickets[ticket].expires <= now) tickets.erase(ticket);
        for (auto *s : sessionKeys(links)) {
            const auto l = lookup(links, s);
            const auto deadline = l.authenticated ? l.expires : l.deadline;
            if (!deadline || deadline <= now) { lost(s); if (!alive || revision != lifecycleRevision) return; }
        }
    }
};
Peer::Peer(ii::runtime::EventLoop& events) : callbacks(events), d(std::make_unique<Private>(this)) {}
// Receivers may borrow stack state already released during unwinding. An
// explicit stop notifies them. Destruction only detaches and reclaims I/O.
Peer::~Peer() {
    d->retiring = true;
    d->relay.detachReceiver(callbacks);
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
    const ii::runtime::Observed<Peer> alive(this);
    const auto revision = d->lifecycleRevision + 1;
    stop();
    if (!alive || revision != d->lifecycleRevision || d->retiring) return false;
    d->error.clear();
    if (!endpoint(options.relayUrl, "wss", "ws") || options.credential.empty() || options.credential.size() > 16384
        || !identifier(options.peerId) || !identifier(options.service) || options.name.size() > 128
        || options.localTimeoutMs < 50 || options.localTimeoutMs > 10000 || options.requestTimeoutMs < 100 || options.requestTimeoutMs > MaximumRelayRequestLifetimeMs) {
        d->error = "Invalid peer identity, credential, URL or timeout."; detail::notifyReceiver([&] { stateChanged.publish(); }); return false;
    }
    d->options = options;
    if (handler) d->handler = std::make_shared<RequestHandler>(std::move(handler));
    d->fatal = false; d->backoff = 1000;
    if (options.localEnabled && options.localHostingEnabled && options.hostFiles) {
        d->server = listener(callbacks.events, options.listenAddress, options.localPort, options.localTls, d->error);
        if (!d->server) { detail::notifyReceiver([&] { stateChanged.publish(); }); return false; }
        d->server.get()->newConnection.subscribe(callbacks, [this] {
            while (d->server->hasPendingConnections()) {
                auto *s = d->pool.adopt(d->server->nextPendingConnection());
                if (d->links.size() >= 64) { s->close(); d->pool.retire(s); continue; }
                Private::Link link; link.deadline = (nowMillis() + 1000 * std::int64_t(5));
                d->links[s] = link; d->attach(s); d->schedule();
            }
        });
    }
    d->running = true; d->openRelay();
    return alive && revision == d->lifecycleRevision && !d->retiring;
}
void Peer::stop() {
    const ii::runtime::Observed<Peer> alive(this);
    const auto revision = ++d->lifecycleRevision;
    d->running = false; d->retry.stop(); d->authTimer.stop(); d->timer.stop();
    d->server.reset(); d->resetLocal();
    d->ready = false; d->relay.abort();
    if (!alive || revision != d->lifecycleRevision) return;
    if (d->retiring) { d->requests.clear(); return; }
    for (const auto &id : sessionKeys(d->requests)) {
        d->finish(id, protocol::error("stopped"));
        if (!alive || revision != d->lifecycleRevision) return;
    }
    d->directory = {}; d->account.clear(); d->options.credential.clear(); d->handler = {};
    detail::notifyReceiver([&] { stateChanged.publish(); }); if (alive && revision == d->lifecycleRevision) detail::notifyReceiver([&] { peersChanged.publish(); });
}
bool Peer::isReady() const { return d->ready; }
ii::json::Array Peer::peers() const { return d->directory; }
std::string Peer::accountId() const { return d->account; }
std::string Peer::errorString() const { return d->error; }
std::uint16_t Peer::localPort() const { return d->server ? d->server->serverPort() : 0; }
void Peer::refreshPeers() { if (d->ready) send(&d->relay, {{"type", "list"}}); }
std::string Peer::request(const std::string &peer, const ii::json::Object &payload) {
    const auto id = uuid();
    if (d->requests.size() >= 32 || ii::json::serialize(payload).size() > WireLimit - 1024) {
        callbacks.defer([this, id] { detail::notifyReceiver([&] { completed.publish(id, protocol::error("request_too_large_or_busy"), {}); }); }); return id;
    }
    d->requests[id] = {peer, payload, {}, {}, (nowMillis() + std::int64_t(d->options.requestTimeoutMs))};
    d->schedule();
    callbacks.defer([this, id] { d->startRequest(id); }); return id;
}
std::string Peer::createPairingOffer() {
    const auto id = uuid();
    if (d->ready) send(&d->relay, {{"type", "pair-offer"}, {"id", id}});
    else callbacks.defer([this, id] { detail::notifyReceiver([&] { pairingEvent.publish({{"id", id}, {"status", "error"}, {"error", "not_connected"}}); }); });
    return id;
}
std::string Peer::claimPairingOffer(const std::string &code, const std::string &host) {
    const auto id = uuid();
    if (d->ready) send(&d->relay, {{"type", "pair-claim"}, {"id", id}, {"code", code}, {"host", host}});
    else callbacks.defer([this, id] { detail::notifyReceiver([&] { pairingEvent.publish({{"id", id}, {"status", "error"}, {"error", "not_connected"}}); }); });
    return id;
}
void Peer::confirmPairing(const std::string &id) { if (d->ready) send(&d->relay, {{"type", "pair-confirm"}, {"pairingId", id}}); }
void Peer::cancelPairing(const std::string &id) { if (d->ready && !id.empty()) send(&d->relay, {{"type", "pair-cancel"}, {"id", id}}); }
std::optional<std::chrono::milliseconds> Peer::nextDeadline() const {
    if (!d->timer.active()) return {};
    return d->timer.remaining();
}

}
