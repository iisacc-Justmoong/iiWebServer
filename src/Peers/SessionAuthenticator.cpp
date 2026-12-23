#include "WebServer.h"
#include "SessionResponse.h"
#include "Protocol.h"
#include "../Transport/RuntimePump.h"
#include <iiNetwork/Http.h>
#include <QPointer>
#include <QTimer>

namespace iiWebServer {
class SessionAuthenticator::Private {
public:
    QUrl url;
    std::shared_ptr<detail::RuntimePump> runtime = std::make_shared<detail::RuntimePump>(4096);
    QHash<QString, std::shared_ptr<ii::network::Http>> requests;
};
SessionAuthenticator::SessionAuthenticator(QUrl url, QObject *parent) : QObject(parent), d(std::make_unique<Private>()) {
    d->url = std::move(url);
}
SessionAuthenticator::~SessionAuthenticator() = default;
void SessionAuthenticator::authenticate(const QByteArray &cookie, AuthCompletion done) {
    if (!protocol::endpoint(d->url, "https", "http") || cookie.isEmpty() || cookie.size() > 16384
        || cookie.contains('\r') || cookie.contains('\n') || cookie.contains('\0') || d->requests.size() >= 64) { done({}); return; }
    ii::network::HttpRequest request;
    request.url = d->url.toEncoded().toStdString(); request.method = "POST";
    request.headers = {{"Cookie", cookie.toStdString()}, {"Accept", "application/json"}, {"Content-Type", "application/json"},
        {"Origin", d->url.adjusted(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment | QUrl::RemoveUserInfo).toEncoded().toStdString()}};
    request.follow_redirects = false; request.enable_cookies = false;
    request.proxy.type = ii::network::ProxyType::disabled;
    request.timeout = std::chrono::milliseconds(5000); request.maximum_bytes = 65536;
    request.body = R"({"query":"query AccountSession { accountSession { account { sub } } }"})";
    const auto id = protocol::uuid();
    auto http = std::make_shared<ii::network::Http>(d->runtime->events()); d->requests.insert(id, http);
    const QPointer<SessionAuthenticator> owner(this);
    auto result = http->request(std::move(request), [owner, id, done](ii::network::HttpResponse response) {
        if (!owner) return;
        Principal principal;
        if (const auto subject = detail::accountSessionSubject(response)) {
            principal.accountId = QString::fromUtf8(subject->data(), static_cast<qsizetype>(subject->size()));
            principal.expiresAt = QDateTime::currentDateTimeUtc().addSecs(60);
            if (!protocol::live(principal)) principal = {};
        }
        owner->d->requests.remove(id);
        done(principal);
    });
    if (!result) { d->requests.remove(id); done({}); return; }
}
void SessionAuthenticator::authenticateDevice(const QByteArray &cookie, DeviceAuthCompletion done) {
    if (!protocol::endpoint(d->url, "https", "http") || cookie.isEmpty() || cookie.size() > 16384
        || cookie.contains('\r') || cookie.contains('\n') || cookie.contains('\0') || d->requests.size() >= 64) { done({}); return; }
    ii::network::HttpRequest request;
    request.url = d->url.toEncoded().toStdString(); request.method = "POST";
    request.headers = {{"Cookie", cookie.toStdString()}, {"Accept", "application/json"}, {"Content-Type", "application/json"},
        {"Origin", d->url.adjusted(QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment | QUrl::RemoveUserInfo).toEncoded().toStdString()}};
    request.follow_redirects = false; request.enable_cookies = false;
    request.proxy.type = ii::network::ProxyType::disabled;
    request.timeout = std::chrono::milliseconds(5000); request.maximum_bytes = 65536;
    request.body = R"({"query":"mutation RelaySession { appSession(input: {intent: relay}) { account { sub } device } }"})";
    const auto id = protocol::uuid();
    auto http = std::make_shared<ii::network::Http>(d->runtime->events()); d->requests.insert(id, http);
    const QPointer<SessionAuthenticator> owner(this);
    auto result = http->request(std::move(request), [owner, id, done](ii::network::HttpResponse response) {
        if (!owner) return;
        DevicePrincipal principal;
        if (const auto identity = detail::accountDeviceSession(response)) {
            principal.account.accountId = QString::fromUtf8(identity->first.data(), static_cast<qsizetype>(identity->first.size()));
            principal.deviceId = QString::fromUtf8(identity->second.data(), static_cast<qsizetype>(identity->second.size()));
            principal.account.expiresAt = QDateTime::currentDateTimeUtc().addSecs(60);
            if (!protocol::live(principal.account) || !protocol::identifier(principal.deviceId)) principal = {};
        }
        owner->d->requests.remove(id); done(principal);
    });
    if (!result) { d->requests.remove(id); done({}); }
}
}
