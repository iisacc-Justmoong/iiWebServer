#pragma once
#include <random>
#include <stdexcept>
#include <map>
#include <iiSDKCore/Core/Time/Utc.h>
#include <iiSDKCore/Core/Text/Uri.h>
#include <openssl/rand.h>

#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <cstdint>
#include <regex>

#include "WebServer.h"
#include "BinaryFrame.h"
#include "NetworkTransport.h"

namespace iiWebServer::protocol {
inline std::int64_t nowMillis() {
    return ii::core::unix_millis(std::chrono::system_clock::now());
}
/// Separate from the public correlation identifier. No weak fallback is
/// acceptable for a one-time credential when the system RNG is unavailable.
inline std::string secretBytes() {
    std::string bytes(32, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()), 32) != 1)
        throw std::runtime_error("Secure random bytes unavailable");
    return bytes;
}
// Iterate a snapshot when a subscriber may erase a session synchronously.
template<class Map> auto sessionKeys(const Map& table) {
    std::vector<typename Map::key_type> keys;
    keys.reserve(table.size());
    for (const auto& [key, unused] : table) keys.push_back(key);
    return keys;
}
template<class Map> auto lookup(const Map& table, const typename Map::key_type& key) {
    const auto it = table.find(key);
    if (it == table.end()) return typename Map::mapped_type{};
    return it->second;
}
template<class Map> auto withdraw(Map& table, const typename Map::key_type& key) {
    auto item = table.extract(key);
    if (item.empty()) return typename Map::mapped_type{};
    return std::move(item.mapped());
}
/// Pairing URIs admit no fragment, path, credentials, port, or duplicate
/// field. Each version checks its exact set of keys before reading values.
inline auto pairingFields(const std::string& text, std::initializer_list<std::string_view> keys) {
    using Fields = std::map<std::string,std::string>;
    const auto uri = ii::core::parse_uri(text);
    if (!uri || uri->scheme != "society" || uri->host != "pair" || !uri->path.empty() ||
        uri->fragment || uri->port || !uri->query) return Fields{};
    auto fields = ii::core::query_fields(*uri->query);
    if (!fields || fields->size() != keys.size()) return Fields{};
    for (auto key : keys) if (!fields->contains(std::string(key))) return Fields{};
    return std::move(*fields);
}
inline constexpr std::int64_t WireLimit = 1024 * 1024;
// Legacy clients do not advertise a lifetime. New clients may request a
// bounded remaining lifetime so slow network requests do not expire early.
inline constexpr int LegacyRelayRequestLifetimeMs = 15000;
inline constexpr int MaximumRelayRequestLifetimeMs = 120000;
inline ii::json::Object error(const std::string &code) { return {{"ok", false}, {"error", code}}; }
inline std::string uuid() { std::random_device entropy; return ii::core::uuid_v4(entropy); }
inline bool identifier(const std::string &s) {
    static const std::regex pattern("^[a-zA-Z0-9_.:-]{1,128}$");
    return std::regex_search(s, pattern);
}
inline bool loopback(const std::string &host) { const auto address = Address::parse(host); return address && address->is_loopback(); }
inline bool endpoint(const std::string &text, const std::string &secure, const std::string &plain) {
    const auto url = ii::core::parse_uri(text);
    return url && !url->host.empty() && !url->fragment && !url->query &&
        (url->scheme == secure || (url->scheme == plain && loopback(url->host)));
}
inline bool live(const Principal &p) {
    return !p.accountId.empty() && p.accountId.size() <= 256 && p.expiresAt > nowMillis();
}
inline bool send(WebSocket *socket, const ii::json::Object &message) {
    if (!socket || socket->state() != ii::network::SocketState::connected) return false;
    const auto frame = socket->binaryFrames ? BinaryFrame::encode(message) : std::string();
    if (!frame.empty()) {
        if (socket->bytesToWrite() > 4 * WireLimit) { socket->close(1009, "Capacity exceeded"); return false; }
        return socket->sendBinaryMessage(frame) >= 0;
    }
    const auto bytes = ii::json::serialize(message);
    if (bytes.size() > WireLimit || socket->bytesToWrite() > 4 * WireLimit) {
        socket->close(1009, "Capacity exceeded"); return false;
    }
    return socket->sendTextMessage(std::string(bytes)) >= 0;
}
inline ii::json::Object parse(const std::string &text) {
    
    auto d = ii::json::read_document(text).value_or(ii::json::Item{});
    return d.is_object() ? d.object() : ii::json::Object();
}
inline std::unique_ptr<WebSocketServer> listener(ii::runtime::EventLoop& events, const Address &address, std::uint16_t port,
                                               const TlsConfiguration &tls, std::string &error) {
    if (!hasIdentity(tls) && !address.is_loopback()) { error = "TLS certificate and key are required for non-loopback listeners."; return {}; }
    auto server = std::make_unique<WebSocketServer>(events);
    if (!server->listen(address, port, tls)) { error = server->errorString(); return {}; }
    return server;
}
inline bool pinCertificate(TlsConfiguration &tls, const std::string &fingerprint) {
    const auto bytes = ii::core::decode_hex(fingerprint).value_or("");
    if (fingerprint.size() != 64 || bytes.size() != 32 || ii::core::encode_hex(bytes) != fingerprint) return false;
    std::array<unsigned char, 32> pin{}; std::copy(bytes.begin(), bytes.end(), pin.begin());
    tls.policy.trusted_certificate_sha256 = pin; return true;
}
} // namespace iiWebServer::protocol
