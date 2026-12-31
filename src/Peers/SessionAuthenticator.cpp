#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <map>
#include <cstdint>
#include <chrono>
#include <memory>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "WebServer.h"
#include "SessionResponse.h"
#include "Protocol.h"
#include <iiSDKCore/Core/Text/Uri.h>
#include <iiNetwork/Http.h>

namespace iiWebServer {
class SessionAuthenticator::Private {
public:
    std::string url;
    std::map<std::string, std::shared_ptr<ii::network::Http>> requests;
};
SessionAuthenticator::SessionAuthenticator(std::string url, ii::runtime::EventLoop& events) : callbacks(events), d(std::make_unique<Private>()) {
    d->url = std::move(url);
}
SessionAuthenticator::~SessionAuthenticator() = default;
void SessionAuthenticator::authenticate(const std::string &cookie, AuthCompletion done) {
    if (!protocol::endpoint(d->url, "https", "http") || cookie.empty() || cookie.size() > 16384
        || cookie.contains('\r') || cookie.contains('\n') || cookie.contains('\0') || d->requests.size() >= 64) { done({}); return; }
    ii::network::HttpRequest request;
    request.url = d->url; request.method = "POST";
    request.headers = {{"Cookie", cookie}, {"Accept", "application/json"}, {"Content-Type", "application/json"},
        {"Origin", ii::core::parse_uri(d->url)->origin()}};
    request.follow_redirects = false; request.enable_cookies = false;
    request.proxy.type = ii::network::ProxyType::disabled;
    request.timeout = std::chrono::milliseconds(5000); request.maximum_bytes = 65536;
    request.body = R"({"query":"query AccountSession { accountSession { account { sub } } }"})";
    const auto id = protocol::uuid();
    auto http = std::make_shared<ii::network::Http>(callbacks.events); d->requests.emplace(id, http);
    const ii::runtime::Observed<SessionAuthenticator> owner(this);
    auto result = http->request(std::move(request), [owner, id, done](ii::network::HttpResponse response) {
        if (!owner) return;
        Principal principal;
        if (const auto subject = detail::accountSessionSubject(response)) {
            principal.accountId = std::string(subject->data(), static_cast<std::ptrdiff_t>(subject->size()));
            principal.expiresAt = (protocol::nowMillis() + 1000 * std::int64_t(60));
            if (!protocol::live(principal)) principal = {};
        }
        owner->d->requests.erase(id);
        done(principal);
    });
    if (!result) { d->requests.erase(id); done({}); return; }
}
void SessionAuthenticator::authenticateDevice(const std::string &cookie, DeviceAuthCompletion done) {
    if (!protocol::endpoint(d->url, "https", "http") || cookie.empty() || cookie.size() > 16384
        || cookie.contains('\r') || cookie.contains('\n') || cookie.contains('\0') || d->requests.size() >= 64) { done({}); return; }
    ii::network::HttpRequest request;
    request.url = d->url; request.method = "POST";
    request.headers = {{"Cookie", cookie}, {"Accept", "application/json"}, {"Content-Type", "application/json"},
        {"Origin", ii::core::parse_uri(d->url)->origin()}};
    request.follow_redirects = false; request.enable_cookies = false;
    request.proxy.type = ii::network::ProxyType::disabled;
    request.timeout = std::chrono::milliseconds(5000); request.maximum_bytes = 65536;
    request.body = R"({"query":"mutation RelaySession { appSession(input: {intent: relay}) { account { sub } device } }"})";
    const auto id = protocol::uuid();
    auto http = std::make_shared<ii::network::Http>(callbacks.events); d->requests.emplace(id, http);
    const ii::runtime::Observed<SessionAuthenticator> owner(this);
    auto result = http->request(std::move(request), [owner, id, done](ii::network::HttpResponse response) {
        if (!owner) return;
        DevicePrincipal principal;
        if (const auto identity = detail::accountDeviceSession(response)) {
            principal.account.accountId = std::string(identity->first.data(), static_cast<std::ptrdiff_t>(identity->first.size()));
            principal.deviceId = std::string(identity->second.data(), static_cast<std::ptrdiff_t>(identity->second.size()));
            principal.account.expiresAt = (protocol::nowMillis() + 1000 * std::int64_t(60));
            if (!protocol::live(principal.account) || !protocol::identifier(principal.deviceId)) principal = {};
        }
        owner->d->requests.erase(id); done(principal);
    });
    if (!result) { d->requests.erase(id); done({}); }
}
}
