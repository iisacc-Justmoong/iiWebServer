#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <chrono>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "Notification.h"
#include "NetworkTransport.h"
#include <iiSDKCore/Core/Text/Uri.h>
#include <map>
#include <iiNetwork/WebSocket.h>
#include <iiSDKCore/Runtime/Runtime.h>
#include <deque>

namespace iiWebServer {
namespace net = ii::network;
namespace {
std::string hex(const std::array<unsigned char, 32> &value) {
    return std::string(ii::core::encode_hex(std::string(reinterpret_cast<const char *>(value.data()), value.size())));
}
using namespace std::chrono_literals;
net::WebSocketLimits wireLimits() {
    net::WebSocketLimits limits;
    limits.message_bytes = 1024 * 1024;
    limits.buffered_bytes = 2 * 1024 * 1024;
    limits.output_bytes = 4 * 1024 * 1024;
    return limits;
}
void detach(net::ByteStream &stream) {
    stream.connected = {}; stream.readable = {}; stream.disconnected = {};
    stream.failed = {}; stream.drained = {}; stream.read_closed = {}; stream.bytes_written = {};
}
}
bool hasIdentity(const TlsConfiguration &tls) {
    const auto &id = tls.policy.identity;
    return (!id.certificate_chain_file.empty() && !id.private_key_file.empty()) ||
        (!id.certificate_chain_pem.empty() && !id.private_key_pem.empty());
}
std::string certificateFingerprint(const TlsConfiguration &tls) {
    const auto &id = tls.policy.identity;
    auto info = id.certificate_chain_pem.empty() ? net::inspect_certificate_file(id.certificate_chain_file)
                                              : net::inspect_certificate(id.certificate_chain_pem);
    return info ? hex(info->certificate_sha256) : std::string();
}
struct WebSocket::Private : std::enable_shared_from_this<WebSocket::Private> {
    WebSocket *owner;

    std::unique_ptr<net::ByteStream> stream;
    std::optional<net::WebSocketSession> session;
    TlsConfiguration tls;
    ii::runtime::Alarm deadline;
    std::unique_ptr<ii::runtime::Runtime> resolver;
    std::string error;
    ii::core::Uri url;
    bool server = false, notified = false, transportClosing = false;
    net::SocketState state = net::SocketState::closed;
    std::string output;
    std::vector<net::IpEndpoint> addresses;
    std::size_t nextAddress = 0;
    std::uint64_t generation = 0;
    // Distinguishes explicit open/abort/close calls made by synchronous
    // observers while a previous open is retiring this transport.
    std::uint64_t operationRevision = 0;
    explicit Private(WebSocket *q) : owner(q), deadline(q->callbacks.events) {}
    ~Private() { if (stream) { detach(*stream); stream->close(); } }
    void finish(std::string message = {}) {
        if (state == net::SocketState::closed || state == net::SocketState::failed) return;
        error = std::move(message); state = error.empty() ? net::SocketState::closed : net::SocketState::failed;
        ++generation;
        deadline.stop(); if (stream) { detach(*stream); stream->close(); }
        session.reset(); output.clear();
        const auto keep = shared_from_this();
        const ii::runtime::Observed<WebSocket> alive(owner);
        if (alive && !error.empty()) detail::notifyReceiver([&] { alive->errorOccurred.publish(); });
        // An error observer may already have installed a replacement socket.
        // A disconnect from this retired instance must not tear it down.
        if (alive && alive->d.get() == this && !notified) { notified = true; detail::notifyReceiver([&] { alive->disconnected.publish(); }); }
    }
    void flush() {
        if (!session || !stream || !stream->is_connected()) return;
        output += session->take_output();
        if (output.size() + stream->pending_bytes() > 5 * 1024 * 1024) { finish("WebSocket output capacity exceeded"); return; }
        if (!output.empty() && stream->write(output)) output.clear();
        // A second graceful-close call would abort an already closing stream
        // and discard the response queued immediately before the close frame.
        if (state == net::SocketState::closing && output.empty() && !transportClosing) {
            transportClosing = true; stream->close(true);
        }
    }
    void opened() {
        if (!owner || state != net::SocketState::connecting) return;
        state = net::SocketState::connected; deadline.stop(); detail::notifyReceiver([&] { owner->connected.publish(); });
    }
    void receive(std::string bytes) {
        if (!session || !owner) return;
        auto events = session->receive(bytes);
        if (!events) { finish(std::string(events.error().message)); return; }
        for (const auto &event : *events) {
            if (!owner || !session) return;
            if (event.kind == net::WebSocketEventKind::upgrade_request) {
                auto accepted = session->accept();
                if (!accepted) { finish(std::string(accepted.error().message)); return; }
                flush(); opened();
                // A peer may send its first frame in the same TCP read.
                if (session) receive({});
            } else if (event.kind == net::WebSocketEventKind::opened) opened();
            else if (event.kind == net::WebSocketEventKind::text) detail::notifyReceiver([&] { owner->textMessageReceived.publish(std::string(event.payload)); });
            else if (event.kind == net::WebSocketEventKind::binary) detail::notifyReceiver([&] { owner->binaryMessageReceived.publish(std::string(event.payload.data(), event.payload.size())); });
            else if (event.kind == net::WebSocketEventKind::closed) {
                state = net::SocketState::closing; flush();
                if (owner) deadline.once(1000ms);
            }
        }
        flush();
    }
    void dial(std::vector<net::IpEndpoint> endpoints) {
        addresses = std::move(endpoints); nextAddress = 0; dialNext();
    }
    void retry(std::string message) {
        if (state != net::SocketState::connecting || nextAddress == addresses.size()) { finish(std::move(message)); return; }
        ++generation;
        if (stream) { detach(*stream); stream->close(); }
        const auto weak = weak_from_this();
        owner->callbacks.defer([weak] {
            if (auto p = weak.lock(); p && p->owner && p->state == net::SocketState::connecting) p->dialNext();
        });
    }
    void dialNext() {
        const auto p = shared_from_this(); const auto &url = p->url;
        ++generation;
        if (stream) { detach(*stream); stream->close(); stream.reset(); }
        session.reset(); output.clear();
        if (nextAddress == addresses.size()) { finish("No reachable WebSocket endpoint"); return; }
        const auto endpoint = addresses[nextAddress++];
        net::WebSocketClient request;
        request.host = url.authority;
        request.target = url.target();
        auto session = net::WebSocketSession::client(std::move(request), wireLimits());
        if (!session) { p->finish(std::string(session.error().message)); return; }
        p->session.emplace(std::move(*session));
        if (url.scheme == "wss") {
            auto context = net::TlsContext::client(p->tls);
            if (!context) { p->finish(std::string(context.error().message)); return; }
            net::TlsStreamOptions bounds; bounds.receive_bytes = 2 * 1024 * 1024; bounds.pending_bytes = 5 * 1024 * 1024;
            auto socket = std::make_unique<net::TlsStream>(p->owner->callbacks.events, *context, bounds);
            auto result = socket->connect(endpoint, url.host);
            p->stream = std::move(socket);
            if (!result) { p->retry(std::string(result.error().message)); return; }
        } else {
            auto socket = std::make_unique<net::Tcp>(p->owner->callbacks.events);
            net::TcpOptions bounds; bounds.stream.receive_bytes = 2 * 1024 * 1024; bounds.stream.pending_bytes = 5 * 1024 * 1024;
            auto result = socket->connect(endpoint, bounds); p->stream = std::move(socket);
            if (!result) { p->retry(std::string(result.error().message)); return; }
        }
        p->attach();
    }
    void attach() {
        const auto weak = weak_from_this();
        const auto current = generation;
        stream->connected = [weak, current] { if (auto p = weak.lock(); p && p->generation == current) p->flush(); };
        stream->readable = [weak, current] { if (auto p = weak.lock(); p && p->generation == current) p->receive(p->stream->read()); };
        stream->drained = [weak, current] { if (auto p = weak.lock(); p && p->generation == current) p->flush(); };
        stream->failed = [weak, current](std::string text) { if (auto p = weak.lock(); p && p->generation == current) p->retry(std::string(text)); };
        stream->disconnected = [weak, current] {
            if (auto p = weak.lock(); p && p->generation == current) {
                if (p->state == net::SocketState::connecting) p->retry("WebSocket endpoint disconnected during handshake");
                else p->finish();
            }
        };
        stream->read_closed = stream->disconnected;
        const auto remaining = deadline.active() ? deadline.remaining() : 5000ms;
        deadline.elapsed = [weak] {
            if (auto p = weak.lock()) p->finish(p->state == net::SocketState::closing ? std::string{} : "WebSocket handshake timeout");
        };
        if (!deadline.once(std::max(1ms, remaining))) { finish("No WebSocket deadline capacity"); return; }
        if (stream->is_connected()) flush();
    }
};
WebSocket::WebSocket(ii::runtime::EventLoop& events) : callbacks(events), d(std::make_shared<Private>(this)) {}
WebSocket::~WebSocket() { d->owner = nullptr; d->finish(); }
void WebSocket::setTlsConfiguration(TlsConfiguration tls) { d->tls = std::move(tls); }
void WebSocket::open(const std::string &url) {
    const ii::runtime::Observed<WebSocket> alive(this);
    const auto previous = d;
    const auto revision = previous->operationRevision + 1;
    abort();
    if (!alive || d != previous || previous->operationRevision != revision) return;
    const auto config = previous->tls;
    previous->owner = nullptr;
    d = std::make_shared<Private>(this); d->tls = config; d->url = ii::core::parse_uri(url).value_or(ii::core::Uri{});
    d->state = net::SocketState::connecting;
    const auto weak = std::weak_ptr<Private>(d);
    d->deadline.elapsed = [weak] {
        if (auto p = weak.lock()) p->finish("WebSocket resolution timeout");
    };
    if (!d->deadline.once(5000ms)) { d->finish("No WebSocket deadline capacity"); return; }
    if (!callbacks.defer([weak] {
        const auto p = weak.lock(); if (!p || !p->owner || p->state != net::SocketState::connecting) return;
        const auto &url = p->url;
        if ((url.scheme != "ws" && url.scheme != "wss") || url.host.empty() || url.fragment) {
            p->finish("Invalid WebSocket URL"); return;
        }
        const auto port = url.port.value_or(url.scheme == "wss" ? 443 : 80);
        if (auto address = net::IpAddress::parse(url.host)) { p->dial({{*address, std::uint16_t(port)}}); return; }
        p->resolver = std::make_unique<ii::runtime::Runtime>(ii::runtime::RuntimeOptions{1, 1});
        const auto sender = p->owner->callbacks.events.sender();
        auto admission = p->resolver->post([weak, sender, host = url.host, port] {
            auto endpoints = net::resolve_host(host, std::uint16_t(port));
            const auto delivery = sender.post([weak, endpoints = std::move(endpoints)]() mutable {
                const auto p = weak.lock(); if (!p || !p->owner || p->state != net::SocketState::connecting) return;
                if (!endpoints || endpoints->empty()) { p->finish("Cannot resolve WebSocket endpoint"); return; }
                p->dial(std::move(*endpoints));
            });
            (void)delivery; // The bounded handshake deadline also covers a full delivery queue.
        });
        if (!admission) p->finish("WebSocket resolver is busy");
    })) d->finish("WebSocket dispatch queue is full");
}
void WebSocket::detachReceiver(const ii::runtime::CallbackScope& receiver) {
    connected.unsubscribe(receiver);
    disconnected.unsubscribe(receiver);
    errorOccurred.unsubscribe(receiver);
    textMessageReceived.unsubscribe(receiver);
    binaryMessageReceived.unsubscribe(receiver);
}
void WebSocket::abort() { auto p = d; ++p->operationRevision; p->finish(); }
void WebSocket::close(std::uint16_t code, const std::string &reason) {
    auto p = d;
    ++p->operationRevision;
    if (!p->session || p->state != net::SocketState::connected) { p->finish(); return; }
    auto result = p->session->close(code, reason);
    if (!result) { p->finish(std::string(result.error().message)); return; }
    p->state = net::SocketState::closing; p->flush(); p->deadline.once(1000ms);
}
std::int64_t WebSocket::sendTextMessage(const std::string &text) {
    auto p = d; if (!p->session || p->state != net::SocketState::connected) return -1;
    const auto bytes = text;
    if (bytesToWrite() + bytes.size() > 4 * 1024 * 1024) { p->finish("WebSocket output capacity exceeded"); return -1; }
    auto result = p->session->send_text(std::string_view(bytes.data(), bytes.size()));
    if (!result) { p->finish(std::string(result.error().message)); return -1; }
    p->flush(); return bytes.size();
}
std::int64_t WebSocket::sendBinaryMessage(const std::string &bytes) {
    auto p = d; if (!p->session || p->state != net::SocketState::connected) return -1;
    if (bytesToWrite() + bytes.size() > 4 * 1024 * 1024) { p->finish("WebSocket output capacity exceeded"); return -1; }
    auto result = p->session->send_binary(std::string_view(bytes.data(), bytes.size()));
    if (!result) { p->finish(std::string(result.error().message)); return -1; }
    p->flush(); return bytes.size();
}
void WebSocket::ping() {
    auto p = d; if (!p->session || p->state != net::SocketState::connected) return;
    const auto result = p->session->ping();
    if (!result) { p->finish(std::string(result.error().message)); return; }
    p->flush();
}
net::SocketState WebSocket::state() const { return d->state; }
std::int64_t WebSocket::bytesToWrite() const { return d->output.size() + (d->stream ? d->stream->pending_bytes() : 0); }
std::string WebSocket::errorString() const { return d->error; }
std::string WebSocket::peerAddress() const {
    const auto endpoint = d->stream ? d->stream->peer_endpoint() : std::nullopt;
    return endpoint ? std::string(endpoint->address.string()) : std::string();
}
std::string WebSocket::peerCertificateFingerprint() const {
    const auto *tls = dynamic_cast<net::TlsStream *>(d->stream.get());
    const auto info = tls ? tls->connection_info() : std::nullopt;
    return info && info->peer_certificate ? hex(info->peer_certificate->certificate_sha256) : std::string();
}
struct WebSocketServer::Private {
    WebSocketServer *owner;

    std::unique_ptr<net::Listener> plain;
    std::unique_ptr<net::TlsListener> secure;
    // A completed connection moves to its consumer. A pending handshake
    // has exactly one owner even when a callback shuts down the listener.
    std::deque<std::unique_ptr<WebSocket>> pending;
    std::map<WebSocket*, std::unique_ptr<WebSocket>> handshakes;
    std::string error;
    explicit Private(WebSocketServer *q) : owner(q) {}
    void accept(std::unique_ptr<net::ByteStream> stream) {
        if (handshakes.size() + pending.size() >= 64) { stream->close(); return; }
        auto session = net::WebSocketSession::server(wireLimits());
        if (!session) { stream->close(); return; }
        auto accepted = std::make_unique<WebSocket>(owner->callbacks.events);
        auto* socket = accepted.get();
        auto p = socket->d;
        p->server = true;
        p->state = net::SocketState::connecting;
        p->session.emplace(std::move(*session));
        p->stream = std::move(stream);
        handshakes.emplace(socket, std::move(accepted));
        socket->connected.subscribe(owner->callbacks, [this, socket] {
            auto found = handshakes.extract(socket);
            if (found.empty()) return;
            pending.push_back(std::move(found.mapped()));
            owner->newConnection.publish();
        });
        socket->disconnected.subscribe(owner->callbacks, [this, socket] {
            handshakes.erase(socket);
            std::erase_if(pending, [socket](const auto& item) { return item.get() == socket; });
        });
        p->attach();
    }
};
WebSocketServer::WebSocketServer(ii::runtime::EventLoop& events) : callbacks(events), d(std::make_unique<Private>(this)) {}
WebSocketServer::~WebSocketServer() = default;
bool WebSocketServer::listen(const Address &address, std::uint16_t port, const TlsConfiguration &tls) {
    if (hasIdentity(tls)) {
        auto context = net::TlsContext::server(tls);
        if (!context) { d->error = std::string(context.error().message); return false; }
        net::TlsStreamOptions bounds; bounds.receive_bytes = 2 * 1024 * 1024; bounds.pending_bytes = 5 * 1024 * 1024;
        d->secure = std::make_unique<net::TlsListener>(callbacks.events, *context, bounds);
        d->secure->accepted = [this](auto stream) { d->accept(std::move(stream)); };
        auto result = d->secure->listen({address, port});
        if (!result) { d->error = std::string(result.error().message); return false; }
    } else {
        if (!address.is_loopback()) { d->error = "TLS is required for non-loopback listeners"; return false; }
        d->plain = std::make_unique<net::Listener>(callbacks.events);
        d->plain->accepted = [this](auto stream) { d->accept(std::move(stream)); };
        net::ListenerOptions bounds; bounds.accepted_socket.stream.receive_bytes = 2 * 1024 * 1024;
        bounds.accepted_socket.stream.pending_bytes = 5 * 1024 * 1024;
        auto result = d->plain->listen({address, port}, bounds);
        if (!result) { d->error = std::string(result.error().message); return false; }
    }
    return true;
}
std::uint16_t WebSocketServer::serverPort() const { return d->secure ? d->secure->port() : d->plain ? d->plain->port() : 0; }
bool WebSocketServer::hasPendingConnections() const { return !d->pending.empty(); }
std::unique_ptr<WebSocket> WebSocketServer::nextPendingConnection() {
    if (d->pending.empty()) return {};
    auto result = std::move(d->pending.front());
    d->pending.pop_front();
    result->detachReceiver(callbacks);
    return result;
}
std::string WebSocketServer::errorString() const { return d->error; }
}
