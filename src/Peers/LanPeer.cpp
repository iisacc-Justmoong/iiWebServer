#include "../Transport/ConnectionStore.h"
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <chrono>
#include <regex>
#include <memory>
#include <iiSDKCore/Core/Text/Uri.h>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "../Transport/Notification.h"
#include "LanPeer.h"
#include "Protocol.h"
#ifdef IIWEBSERVER_LAN_HOST
#include "LanIdentity.h"
#endif
#include <algorithm>
#include <limits>

namespace iiWebServer {
using namespace protocol;
namespace {
bool hexToken(const std::string &text) {
    static const std::regex pattern("^[a-f0-9]{64}$");
    return std::regex_search(text, pattern);
}
bool validLink(const LanLink &link) {
    if (link.addresses.empty() || link.addresses.size() > 8 || !link.port || !identifier(link.hostId)
        || link.name.empty() || link.name.size() > 128 || !hexToken(link.fingerprint) || !hexToken(link.code)
        || !link.expiresAt) return false;
    for (const auto &address : link.addresses) if (!LanLink::localAddress(address)) return false;
    return true;
}
std::string randomCode() {
    return ii::core::encode_hex(secretBytes());
}
std::string authenticationContext(const LanLink &link, const std::string &peer, const std::string &nonce) {
    return ii::json::serialize(ii::json::Array{link.hostId, peer, link.fingerprint, link.code, nonce});
}
std::string verification(const LanLink &link, const std::string &peerId, const std::string &nonce) {
    auto digest = iiFileProvider::native::sha256((link.fingerprint + ':' + link.code + ':' + peerId + ':' + nonce)).substr(0,12);
    for (auto& c : digest) if (c >= 'a' && c <= 'f') c -= 'a' - 'A';
    return std::string(digest.substr(0, 4) + '-' + digest.substr(4, 4) + '-' + digest.substr(8, 4));
}
bool sameCode(const std::string &a, const std::string &b) {
    const auto first = a, second = b;
    if (first.size() != 64 || second.size() != 64) return false;
    unsigned diff = 0; for (int i = 0; i < 64; ++i) diff |= static_cast<unsigned char>(first[i] ^ second[i]);
    return diff == 0;
}
std::vector<std::string> lanAddresses() {
    std::vector<std::string> result;
    for (const auto &entry : ii::network::interfaces()) {
        const auto text = std::string(entry.address);
        if (!entry.loopback && LanLink::localAddress(text) && !std::ranges::contains(result, text)) result.push_back(text);
    }
    if (result.size() > 8) result.resize(8); return result;
}
}
bool LanLink::localAddress(const std::string &text) {
    const auto address = Address::parse(text);
    if (!address || address->family() != ii::network::AddressFamily::ipv4 || text != address->string()) return false;
    const auto &bytes = address->bytes();
    return address->is_loopback() || bytes[0] == 10 || (bytes[0] == 172 && bytes[1] >= 16 && bytes[1] <= 31)
        || (bytes[0] == 192 && bytes[1] == 168);
}
std::string LanLink::encode() const {
    if (!validLink(*this)) return {};
    auto text = "society://pair?v=2&addresses=" + ii::core::join_fields(addresses, ',')
        + "&port=" + std::to_string(port) + "&host=" + ii::core::percent_encode(hostId)
        + "&name=" + ii::core::percent_encode(name) + "&fingerprint=" + fingerprint
        + "&code=" + code + "&expires=" + std::to_string(expiresAt);
    return text.size() <= 2048 ? text : std::string{};
}
bool LanLink::decode(const std::string& text, LanLink* result) {
    if (!result || text.size() > 2048) return false;
    const auto fields = pairingFields(text, {"v","addresses","port","host","name","fingerprint","code","expires"});
    if (fields.empty() || fields.at("v") != "2") return false;
    LanLink link;
    link.addresses = ii::core::split_fields(fields.at("addresses"), ',');
    link.port = ii::core::parse_integer<std::uint16_t>(fields.at("port")).value_or(0);
    link.hostId = fields.at("host");
    link.name = fields.at("name");
    link.fingerprint = fields.at("fingerprint");
    link.code = fields.at("code");
    link.expiresAt = ii::core::parse_integer<std::int64_t>(fields.at("expires")).value_or(0);
    if (!validLink(link)) return false;
    *result = std::move(link);
    return true;
}
class LanPeer::Private {
public:
    struct Session { std::string id, name; bool paired = false; std::int64_t deadline{}; bool awaitingApproval = false; bool binary = false; std::string authentication; };
    LanPeer *q;
    detail::ConnectionStore pool;
    std::unique_ptr<WebSocketServer> server;
    ii::runtime::Observed<WebSocket> client;
    std::map<WebSocket *, Session> clients;
    std::map<std::string, std::int64_t> requests;
    // A handler may synchronously tear down its own connection. Keep just
    // the callable and its value arguments alive across the invocation.
    std::shared_ptr<const RequestHandler> handler;
    std::shared_ptr<const PairingSigner> signer;
    std::shared_ptr<const PairingVerifier> verifier;
    std::string authentication;
    bool authenticated = false;
    LanLink offer, joining;
    std::string phase = "idle", error, qr, peerName, clientId, clientName, connectionError;
    std::string expectedPeer, verificationCode, clientNonce;
    ii::runtime::Alarm timer{q->callbacks.events};
    std::int64_t deadline{}, connectDeadline{};
    int addressIndex = 0;
    bool clientPaired = false, helloSent = false, stopping = false, retiring = false;
    // A synchronous observer can replace a transport or pairing offer while
    // an older operation is notifying it. Track these independently: creating
    // an offer is a normal reaction to a host-start notification.
    std::uint64_t lifecycleRevision = 0, pairingRevision = 0;
    // Every local provider failure belongs to this one request. Callback
    // exceptions do not supply a proof or authorize a pairing.
    ii::json::Object handle(std::string id, const ii::json::Object &payload) const {
        const auto active = handler;
        try { if (active) return (*active)(id, payload); }
        catch (...) {}
        return protocol::error("host_error");
    }
    ii::json::Object sign(const std::string &context) const {
        const auto active = signer;
        try { if (active) return (*active)(context); }
        catch (...) {}
        return {};
    }
    bool verify(const std::string &context, const ii::json::Object &proof) const {
        const auto active = verifier;
        try { return active && (*active)(context, proof); }
        catch (...) { return false; }
    }
    explicit Private(LanPeer *owner) : q(owner) {
        timer.elapsed = [this] {
            const ii::runtime::Observed<LanPeer> alive(q); sweep(); if (alive) schedule();
        };
        q->changed.subscribe(q->callbacks, [this] { schedule(); });
        q->completed.subscribe(q->callbacks, [this] { schedule(); });
    }
    void schedule() {
        const auto now = nowMillis(); std::int64_t next{};
        const auto include = [&](const std::int64_t &value) {
            if (value && (!next || value < next)) next = value;
        };
        if (!qr.empty()) {
            include(offer.expiresAt);
            const auto remaining = (offer.expiresAt - now);
            if (remaining > 0) include((now + std::int64_t((remaining - 1) % 1000 + 1)));
        }
        for (const auto &[key, session] : clients) if (!session.paired) include(session.deadline);
        if (client && !clientPaired) { include(deadline); if (!helloSent) include(connectDeadline); }
        for (const auto &[key, value] : requests) include(value);
        if (!next) { timer.stop(); return; }
        const auto delay = std::clamp<std::int64_t>((next - now), 0, (std::numeric_limits<int>::max)());
        timer.once(std::chrono::milliseconds(int(delay)));
    }
    void fail(std::string message) {
        error = std::move(message); phase = "error"; qr.clear(); joining.code.clear(); clientPaired = false;
        if (client) { auto *socket = client.get(); client = nullptr; socket->detachReceiver(q->callbacks); socket->abort(); auto retired = pool.retire(socket); }
        const auto pending = sessionKeys(requests); requests.clear(); const ii::runtime::Observed<LanPeer> alive(q);
        const auto revision = lifecycleRevision;
        for (const auto &id : pending) {
            detail::notifyReceiver([&] { q->completed.publish(id, protocol::error("connection_lost"), "local"); });
            if (!alive || revision != lifecycleRevision) return;
        }
        detail::notifyReceiver([&] { q->changed.publish(); });
    }
    bool pinned(WebSocket *socket) const {
        return socket->peerCertificateFingerprint() == joining.fingerprint;
    }
    void openAddress() {
        if (client) { auto *old = client.get(); client = nullptr; old->detachReceiver(q->callbacks); old->abort(); auto retired = pool.retire(old); }
        if (addressIndex >= joining.addresses.size()) { fail("Cannot reach the desktop. Use the same Wi-Fi or LAN and allow Society in the firewall. " + connectionError); return; }
        auto *socket = pool.adopt(std::make_unique<WebSocket>(q->callbacks.events)); client = socket;
        TlsConfiguration tls;
        if (!pinCertificate(tls, joining.fingerprint)) { fail("Invalid desktop certificate fingerprint."); return; }
        socket->setTlsConfiguration(std::move(tls)); helloSent = false;
        socket->connected.subscribe(q->callbacks, [this, socket] {
            if (!pinned(socket)) { fail("The desktop certificate does not match the QR code."); return; }
            helloSent = true; phase = "verifying";
            clientNonce = randomCode(); verificationCode = verification(joining, clientId, clientNonce);
            authenticated = false;
            authentication = authenticationContext(joining, clientId, clientNonce);
            const ii::runtime::Observed<LanPeer> alive(q);
            const auto proof = sign("client\n" + authentication);
            if (!alive || client != socket) return;
            if ((signer || verifier) && (!signer || !verifier || proof.empty())) { fail("Account authentication required."); return; }
            send(socket, {{"proof", proof}, {"type", "pair"}, {"host", joining.hostId}, {"code", joining.code}, {"peerId", clientId}, {"name", clientName}, {"nonce", clientNonce}, {"binary", 1}});
            if (!alive || client != socket) return;
            joining.code.clear(); detail::notifyReceiver([&] { q->changed.publish(); });
        });
        socket->textMessageReceived.subscribe(q->callbacks, [this](const std::string &text) { clientMessage(parse(text)); });
        socket->binaryMessageReceived.subscribe(q->callbacks, [this, socket](const std::string &frame) {
            if (!clientPaired || !socket->binaryFrames) { fail("Unnegotiated binary frame."); return; }
            clientMessage(BinaryFrame::decode(frame));
        });
        socket->errorOccurred.subscribe(q->callbacks, [this, socket] {
            connectionError = socket->errorString();
            if (!helloSent && !stopping) openAddress(); else if (!stopping) fail("The local connection failed. Scan a new QR code.");
        });
        socket->disconnected.subscribe(q->callbacks, [this] { if (!stopping) fail("The desktop disconnected. Scan a new QR code to reconnect."); });
        const auto url = "wss://" + joining.addresses[addressIndex++] + ":" + std::to_string(joining.port);
        connectDeadline = (nowMillis() + 1000 * std::int64_t(4)); schedule(); socket->open(url);
    }
    void clientMessage(const ii::json::Object &m) {
        const ii::runtime::Observed<LanPeer> alive(q);
        const auto source = client;
        if (!source) return;
        const auto type = m.field("type").text();
        if (type == "error") { fail(m.field("error").text("Pairing failed. Scan a new QR code.")); return; }
        if ((type == "verify" || type == "ready") && (signer || verifier)) {
            const bool accepted = verify("host\n" + authentication, m.field("proof").object());
            if (!alive || !source || source != client) return;
            if (!accepted) { fail("Host account authentication failed."); return; }
            authenticated = true;
        }
        if (type == "verify" && phase == "verifying" && m.field("host").text() == joining.hostId) {
            phase = "confirming"; deadline = (nowMillis() + 1000 * std::int64_t(60)); detail::notifyReceiver([&] { q->changed.publish(); }); return;
        }
        if (type == "ready" && (phase == "verifying" || phase == "confirming") && m.field("host").text() == joining.hostId) {
            phase = "verifying";
            const auto result = m.field("files").object();
            if (!result.field("ok").flag() || !result.field("entries").is_array()) { fail("The desktop could not open its Files. Pairing was not completed."); return; }
            send(client.get(), {{"type", "confirm"}}); return;
        }
        if (type == "paired" && phase == "verifying" && m.field("host").text() == joining.hostId) {
            if ((signer || verifier) && !authenticated) { fail("Host account authentication required."); return; }
            clientPaired = true; phase = "paired"; peerName = m.field("name").text();
            client->binaryFrames = (m.field("binary") == 1);
            const auto host = joining.hostId;
            detail::notifyReceiver([&] { q->changed.publish(); });
            if (alive && source && source == client && clientPaired) detail::notifyReceiver([&] { q->paired.publish(host); });
            return;
        }
        if (type == "response" && clientPaired) {
            const auto id = m.field("id").text(); if (!requests.erase(id)) return;
            detail::notifyReceiver([&] { q->completed.publish(id, m.field("result").object(), "local"); }); return;
        }
        fail("The desktop returned an invalid local pairing response.");
    }
    void hostMessage(WebSocket *socket, const ii::json::Object &m) {
        if (!clients.contains(socket)) return;
        const ii::runtime::Observed<LanPeer> alive(q);
        const ii::runtime::Observed<WebSocket> source(socket);
        const auto revision = lifecycleRevision;
        const auto current = [&] { return alive && source && revision == lifecycleRevision && clients.contains(socket); };
        const auto reject = [&](const std::string &message) {
            send(socket, {{"type", "error"}, {"error", message}});
            if (current()) socket->close();
        };
        // Never keep a mutable session reference across callbacks or sends.
        auto session = lookup(clients, socket);
        const auto type = m.field("type").text();
        if (type == "pair" && session.id.empty()) {
            const auto id = m.field("peerId").text(), name = m.field("name").text();
            if (qr.empty() || offer.expiresAt <= nowMillis() || m.field("host").text() != offer.hostId
                || !sameCode(m.field("code").text(), offer.code) || !identifier(id) || id == offer.hostId || name.empty() || name.size() > 128
                || (!expectedPeer.empty() && (expectedPeer != id || !hexToken(m.field("nonce").text())))) {
                reject("This QR code is expired, cancelled, or already used. Show a new QR code."); return;
            }
            for (const auto &[key, other] : clients) if (other.id == id) { reject("This device is already connected."); return; }
            session.authentication = authenticationContext(offer, id, m.field("nonce").text());
            const bool denied = (signer || verifier) && (!signer || !verifier || !hexToken(m.field("nonce").text())
                || !verify("client\n" + session.authentication, m.field("proof").object()));
            if (!current()) return;
            if (denied) {
                reject("Device account authentication failed."); return;
            }
            const auto proof = sign("host\n" + session.authentication);
            if (!current()) return;
            if (signer && proof.empty()) { reject("Host account authentication expired."); return; }
            // Consume before opening Files or reporting success. No iisacc cookie is involved.
            verificationCode = expectedPeer.empty() ? std::string() : verification(offer, id, m.field("nonce").text());
            session.binary = m.field("binary") == 1;
            offer.code.clear(); qr.clear(); session.id = id; session.name = name; session.deadline = (nowMillis() + 1000 * std::int64_t(expectedPeer.empty() ? 15 : 60));
            session.awaitingApproval = !expectedPeer.empty();
            clients[socket] = session;
            if (session.awaitingApproval) {
                phase = "confirming"; peerName = name;
                send(socket, {{"proof", proof}, {"type", "verify"}, {"host", offer.hostId}});
                if (current()) detail::notifyReceiver([&] { q->changed.publish(); });
                return;
            }
            phase = "verifying"; peerName = name;
            const auto files = handle(id, {{"op", "list"}, {"path", ""}});
            if (!current()) return;
            if (!files.field("ok").flag() || !files.field("entries").is_array()) {
                error = "The desktop could not open its Files."; phase = "error"; reject(error);
            } else {
                send(socket, {{"proof", proof}, {"type", "ready"}, {"host", offer.hostId}, {"files", files}});
            }
            if (current()) detail::notifyReceiver([&] { q->changed.publish(); });
            return;
        }
        if (type == "confirm" && !session.id.empty() && !session.paired && !session.awaitingApproval && session.deadline > nowMillis()) {
            clients[socket].paired = true; phase = "paired";
            send(socket, {{"type", "paired"}, {"host", offer.hostId}, {"name", offer.name}, {"binary", session.binary ? 1 : 0}});
            if (!current()) return;
            socket->binaryFrames = (session.binary);
            detail::notifyReceiver([&] { q->changed.publish(); });
            if (current()) detail::notifyReceiver([&] { q->paired.publish(session.id); });
            return;
        }
        if (type == "request" && session.paired && identifier(m.field("id").text()) && m.field("payload").is_object()) {
            const auto result = handle(session.id, m.field("payload").object());
            if (!current()) return;
            send(socket, {{"type", "response"}, {"id", m.field("id")}, {"result", result}}); return;
        }
        reject("Pair the device before requesting Files.");
    }
    void sweep() {
        const auto now = nowMillis(); const ii::runtime::Observed<LanPeer> alive(q);
        const auto revision = lifecycleRevision;
        const auto current = [&] { return alive && revision == lifecycleRevision; };
        if (!qr.empty() && offer.expiresAt <= now) { qr.clear(); offer.code.clear(); phase = "error"; error = "The QR code expired. Show a new code."; detail::notifyReceiver([&] { q->changed.publish(); }); }
        else if (!qr.empty()) detail::notifyReceiver([&] { q->changed.publish(); });
        if (!current()) return;
        // A close can synchronously replace the host and remove other peers.
        for (auto *socket : sessionKeys(clients)) {
            if (!clients.contains(socket) || lookup(clients, socket).paired || lookup(clients, socket).deadline > now) continue;
            socket->close();
            if (!current()) return;
        }
        if (client && !clientPaired) {
            if (deadline <= now) fail("Pairing timed out. Check the local network and scan a new QR code.");
            else if (!helloSent && connectDeadline <= now) openAddress();
            if (!current()) return;
        }
        for (const auto &id : sessionKeys(requests)) if (lookup(requests, id) <= now && requests.erase(id)) {
            detail::notifyReceiver([&] { q->completed.publish(id, protocol::error("timeout"), "local"); });
            if (!current()) return;
        }
    }
};
LanPeer::LanPeer(ii::runtime::EventLoop& events) : callbacks(events), d(std::make_unique<Private>(this)) {}
LanPeer::~LanPeer() { d->retiring = true; stop(); }
bool LanPeer::startHost(std::string hostId, std::string name, RequestHandler handler, std::vector<std::string> addresses, Address bindAddress) {
    if (d->retiring) return false;
    const ii::runtime::Observed<LanPeer> alive(this);
    const auto revision = d->lifecycleRevision + 1;
    stop();
    if (!alive || revision != d->lifecycleRevision || d->retiring) return false;
#ifndef IIWEBSERVER_LAN_HOST
    (void)(hostId); (void)(name); (void)(handler); (void)(addresses); (void)(bindAddress);
    d->fail("Only desktop Society can host Files."); return false;
#else
    if (addresses.empty()) addresses = lanAddresses();
    if (addresses.empty()) { d->fail("Connect this desktop to Wi-Fi or Ethernet before showing a QR code."); return false; }
    for (const auto &address : addresses) if (!LanLink::localAddress(address)) { d->fail("A private local IPv4 address is required."); return false; }
    if (!identifier(hostId) || name.empty() || name.size() > 128 || !handler) { d->fail("Invalid local host identity."); return false; }
    const auto tls = createLanIdentity(addresses);
    if (!hasIdentity(tls)) { d->fail("Could not create the desktop TLS identity."); return false; }
    d->server = listener(callbacks.events, bindAddress, 0, tls, d->error);
    if (!d->server) { d->fail(d->error); return false; }
    d->handler = std::make_shared<RequestHandler>(std::move(handler));
    d->offer = {addresses, d->server->serverPort(), std::move(hostId), std::move(name),
        certificateFingerprint(tls), {}, {}};
    d->server.get()->newConnection.subscribe(callbacks, [this] {
        while (d->server->hasPendingConnections()) {
            auto *socket = d->pool.adopt(d->server->nextPendingConnection());
            if (d->clients.size() >= 8 || !LanLink::localAddress(socket->peerAddress())) { socket->close(); d->pool.retire(socket); continue; }
            d->clients[socket] = {{}, {}, false, (nowMillis() + 1000 * std::int64_t(5))};
            d->schedule();
            socket->textMessageReceived.subscribe(callbacks, [this, socket](const std::string &text) { d->hostMessage(socket, parse(text)); });
            socket->binaryMessageReceived.subscribe(callbacks, [this, socket](const std::string &frame) {
                if (!lookup(d->clients, socket).paired || !socket->binaryFrames) { socket->close(); return; }
                d->hostMessage(socket, BinaryFrame::decode(frame));
            });
            socket->disconnected.subscribe(callbacks, [this, socket] {
                const auto previous = withdraw(d->clients, socket); d->pool.retire(socket);
                if (!previous.id.empty() && !previous.paired && d->phase == "verifying") { d->phase = "error"; d->error = "Pairing was interrupted. Show a new QR code."; }
                detail::notifyReceiver([&] { changed.publish(); });
            });
        }
    });
    d->phase = "hosting"; detail::notifyReceiver([&] { changed.publish(); });
    return alive && revision == d->lifecycleRevision && !d->retiring;
#endif
}
std::string LanPeer::createOffer(int lifetimeSeconds) {
    if (d->retiring || !hosting() || lifetimeSeconds < 1 || lifetimeSeconds > 60) return {};
    const ii::runtime::Observed<LanPeer> alive(this);
    const auto lifecycle = d->lifecycleRevision;
    const auto revision = d->pairingRevision + 1;
    cancelPairing();
    if (!alive || lifecycle != d->lifecycleRevision || revision != d->pairingRevision || d->retiring || !hosting()) return {};
    d->error.clear(); d->phase = "showing"; d->offer.code = randomCode();
    d->offer.expiresAt = (nowMillis() + 1000 * std::int64_t(lifetimeSeconds)); d->qr = d->offer.encode();
    const auto offer = d->qr;
    detail::notifyReceiver([&] { changed.publish(); });
    return alive && lifecycle == d->lifecycleRevision && revision == d->pairingRevision && !d->retiring ? offer : std::string{};
}
bool LanPeer::join(const std::string &qr, std::string peerId, std::string name) {
    if (d->retiring) return false;
    const ii::runtime::Observed<LanPeer> alive(this);
    const auto revision = d->lifecycleRevision + 1;
    stop();
    if (!alive || revision != d->lifecycleRevision || d->retiring) return false;
    LanLink link;
    if (!LanLink::decode(qr, &link) || link.expiresAt <= nowMillis() || !identifier(peerId)
        || name.empty() || name.size() > 128) { d->fail("This is not a valid, current local Society QR code."); return false; }
    d->joining = link; d->clientId = std::move(peerId); d->clientName = std::move(name); d->phase = "connecting";
    d->deadline = (nowMillis() + 1000 * std::int64_t(15)); d->addressIndex = 0;
    d->openAddress();
    if (!alive || revision != d->lifecycleRevision || d->retiring) return false;
    detail::notifyReceiver([&] { changed.publish(); });
    return alive && revision == d->lifecycleRevision && !d->retiring;
}
void LanPeer::cancelPairing() {
    if (d->retiring) return;
    ++d->pairingRevision;
    d->qr.clear(); d->offer.code.clear(); d->expectedPeer.clear(); d->verificationCode.clear();
    for (auto *socket : sessionKeys(d->clients)) if (!lookup(d->clients, socket).paired) { socket->detachReceiver(callbacks); d->clients.erase(socket); socket->abort(); d->pool.retire(socket); }
    if (d->client && !d->clientPaired) { auto *socket = d->client.get(); d->client = nullptr; socket->detachReceiver(callbacks); socket->abort(); d->pool.retire(socket); }
    d->phase = hosting() ? "hosting" : d->clientPaired ? "paired" : "idle"; d->error.clear(); detail::notifyReceiver([&] { changed.publish(); });
}
void LanPeer::stop() {
    const ii::runtime::Observed<LanPeer> alive(this);
    const auto revision = ++d->lifecycleRevision;
    ++d->pairingRevision;
    d->stopping = true; d->timer.stop(); d->server.reset();
    if (d->client) { auto *socket = d->client.get(); d->client = nullptr; socket->detachReceiver(callbacks); socket->abort(); d->pool.retire(socket); }
    for (auto *socket : sessionKeys(d->clients)) { socket->detachReceiver(callbacks); socket->abort(); d->pool.retire(socket); }
    d->clients.clear(); d->clientPaired = false; d->handler = {}; d->offer = {}; d->joining = {}; d->qr.clear(); d->error.clear(); d->peerName.clear();
    d->expectedPeer.clear(); d->verificationCode.clear(); d->clientNonce.clear();
    d->phase = "idle"; d->connectionError.clear(); const auto requests = sessionKeys(d->requests);
    // A destructor must not call observers whose storage may already have
    // expired. Explicit stop retains its normal completion and change events.
    if (d->retiring) { d->requests.clear(); return; }
    for (const auto &id : requests) {
        if (d->requests.erase(id)) detail::notifyReceiver([&] { completed.publish(id, protocol::error("stopped"), "local"); });
        if (!alive || revision != d->lifecycleRevision) return;
    }
    d->stopping = false; detail::notifyReceiver([&] { changed.publish(); });
}
void LanPeer::setPairingAuthentication(PairingSigner signer, PairingVerifier verifier) {
    if (d->retiring) return;
    const ii::runtime::Observed<LanPeer> alive(this);
    const auto revision = d->lifecycleRevision + 1;
    stop();
    if (!alive || revision != d->lifecycleRevision || d->retiring) return;
    d->signer = signer ? std::make_shared<PairingSigner>(std::move(signer)) : nullptr;
    d->verifier = verifier ? std::make_shared<PairingVerifier>(std::move(verifier)) : nullptr;
}
bool LanPeer::hosting() const { return bool(d->server); }
std::string LanPeer::createDeviceOffer(const std::string &peerId, int lifetimeSeconds) {
    if (!identifier(peerId) || peerId == d->offer.hostId) return {};
    const auto link = createOffer(lifetimeSeconds);
    if (!link.empty()) d->expectedPeer = peerId;
    return link;
}
std::string LanPeer::verificationCode() const { return d->phase == "confirming" ? d->verificationCode : std::string(); }
bool LanPeer::confirmDevice() {
    if (d->phase != "confirming") return false;
    for (auto *socket : sessionKeys(d->clients)) {
        auto &session = d->clients[socket];
        if (!session.awaitingApproval || session.deadline <= nowMillis()) continue;
        session.awaitingApproval = false; session.deadline = (nowMillis() + 1000 * std::int64_t(15));
        // Do not hold the session reference across arbitrary provider calls.
        const auto id = session.id;
        const ii::runtime::Observed<LanPeer> alive(this);
        const ii::runtime::Observed<WebSocket> source(socket);
        const auto revision = d->lifecycleRevision;
        const auto current = [&] {
            return alive && source && revision == d->lifecycleRevision && d->clients.contains(socket);
        };
        const auto proof = d->sign("host\n" + session.authentication);
        if (!current()) return false;
        if (d->signer && proof.empty()) { socket->close(); return false; }
        const auto files = d->handle(id, {{"op", "list"}, {"path", ""}});
        if (!current()) return false;
        if (!files.field("ok").flag() || !files.field("entries").is_array()) {
            d->error = "The desktop could not open its Files."; d->phase = "error";
            send(socket, {{"type", "error"}, {"error", d->error}});
            if (current()) socket->close();
            if (current()) detail::notifyReceiver([&] { changed.publish(); });
            return false;
        }
        d->phase = "verifying";
        if (!send(socket, {{"proof", proof}, {"type", "ready"}, {"host", d->offer.hostId}, {"files", files}}) || !current()) return false;
        detail::notifyReceiver([&] { changed.publish(); });
        return current();
    }
    return false;
}
bool LanPeer::connected() const { return d->clientPaired; }
bool LanPeer::binaryTransferEnabled() const { return d->clientPaired && d->client && d->client->binaryFrames; }
std::string LanPeer::phase() const { return d->phase; }
std::string LanPeer::errorString() const { return d->error; }
std::string LanPeer::qrText() const { return d->qr; }
std::string LanPeer::peerName() const { return d->peerName; }
int LanPeer::secondsRemaining() const { return d->qr.empty() ? 0 : std::max(0, int(((d->offer.expiresAt - nowMillis()) + 999) / 1000)); }
ii::json::Array LanPeer::peers() const {
    ii::json::Array result;
    if (d->clientPaired) result.push_back(ii::json::Object{{"peerId", d->joining.hostId}, {"name", d->peerName}});
    return result;
}
std::vector<std::string> LanPeer::pairedDeviceIds() const {
    std::vector<std::string> result;
    if (d->clientPaired) result.push_back(d->joining.hostId);
    for (const auto &[socket,session] : d->clients) if (session.paired) result.push_back(session.id);
    return result;
}
std::string LanPeer::request(const std::string &host, const ii::json::Object &payload) {
    const auto id = uuid();
    if (!d->clientPaired || host != d->joining.hostId || d->requests.size() >= 32 || ii::json::serialize(payload).size() > WireLimit - 1024) {
        callbacks.defer([this, id] { detail::notifyReceiver([&] { completed.publish(id, protocol::error("not_connected_or_busy"), "local"); }); }); return id;
    }
    d->requests[id] = (nowMillis() + 1000 * std::int64_t(15));
    d->schedule();
    callbacks.defer([this, id, payload] {
        if (!d->requests.contains(id)) return;
        const ii::runtime::Observed<LanPeer> alive(this);
        const auto revision = d->lifecycleRevision;
        if (!send(d->client.get(), {{"type", "request"}, {"id", id}, {"payload", payload}})
            && alive && revision == d->lifecycleRevision && d->requests.contains(id)) d->fail("The local connection closed.");
    });
    return id;
}
std::optional<std::chrono::milliseconds> LanPeer::nextDeadline() const {
    if (!d->timer.active()) return {};
    return d->timer.remaining();
}

}
