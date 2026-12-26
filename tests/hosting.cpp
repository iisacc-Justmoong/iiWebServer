#include "CTestSupport.h"
#include "QtEventWait.h"
#include "SignalRecorder.h"
#include <QCoreApplication>
#include "NetworkFixture.h"
#include "TestPaths.h"
#include <QJsonDocument>
#include <iiFileProviderPresentation.h>
#include <iiWebServer.h>
#include <QFile>
#include <QJsonArray>
#include <QPointer>
#include <QTemporaryDir>
#include <QTimer>

using namespace iiWebServer;
namespace {
Authenticator accounts() {
    return [](const QByteArray &token, AuthCompletion done) {
        done({token.startsWith("alice") ? "alice" : token == "bob" ? "bob" : QString(),
              QDateTime::currentDateTimeUtc().addSecs(60)});
    };
}
PeerOptions options(quint16 port, const QString &id, const QByteArray &token = "alice") {
    PeerOptions o;
    o.relayUrl = QUrl(QString("ws://127.0.0.1:%1").arg(port));
    o.credential = token; o.peerId = id; o.name = id;
    o.listenAddress = Address::loopback();
    o.localAddresses = {"127.0.0.1"};
    o.localTimeoutMs = 150; o.requestTimeoutMs = 2000;
    return o;
}
QJsonObject reply(Peer &client, const QString &target, const QJsonObject &payload, QString *route = nullptr) {
    web_test::SignalRecorder done(&client, &Peer::completed);
    const auto id = client.request(target, payload);
    QElapsedTimer time; time.start();
    while (time.elapsed() < 5000) {
        for (const auto &event : done) if (event[0].toString() == id) {
            if (route) *route = event[2].toString();
            return event[1].toJsonObject();
        }
        web_test::processFor(5);
    }
    return {{"error", "test_timeout"}};
}
}

class HostingTests : public QObject {
public:
    // A faulty direct observer cannot suppress the next independent signal.
    // Destruction must never replay a stop into an owner that is unwinding.
    void stopAndTransportFailuresStayLocal() {
        int states = 0, peers = 0, errors = 0, disconnects = 0;
        {
            Peer client;
            connect(&client, &Peer::stateChanged, this, [&] { if (++states == 1) throw 12; });
            connect(&client, &Peer::peersChanged, this, [&] { ++peers; });
            client.stop();
            client.stop();
            CTEST_COMPARE(states, 2);
            CTEST_COMPARE(peers, 2);
        }
        CTEST_COMPARE(states, 2);
        CTEST_COMPARE(peers, 2);
        WebSocket socket;
        connect(&socket, &WebSocket::errorOccurred, this, [&] { ++errors; throw 13; });
        connect(&socket, &WebSocket::disconnected, this, [&] { ++disconnects; });
        socket.open(QUrl("invalid://first"));
        CTEST_WAIT_DEFAULT(errors == 1 && disconnects == 1);
        socket.open(QUrl("invalid://second"));
        CTEST_WAIT_DEFAULT(errors == 2 && disconnects == 2);
    }

    // A policy change made by a direct stop observer cancels the older start.
    // Requiring binding again must still reject an account-only relay.
    // The relay must reject one failed operation, then accept a fresh one.
    // A duplicate completion or a throw after success cannot revoke the result.
    void verifierFailureIsConfinedToItsRequest() {
        int calls = 0;
        RelayServer relay([&](const QByteArray &, AuthCompletion done) {
            if (++calls == 1) throw 1;
            done({"fixture", QDateTime::currentDateTimeUtc().addSecs(60)});
            done({});
            throw 2;
        });
        CTEST_CHECK(relay.listen(Address::loopback()));
        Peer failed, next;
        auto config = options(relay.port(), "fixture-client");
        config.localEnabled = false; config.hostFiles = false;
        CTEST_CHECK(failed.start(config));
        CTEST_WAIT_DEFAULT(!failed.errorString().isEmpty());
        CTEST_CHECK(!failed.isReady());
        failed.stop();
        CTEST_CHECK(next.start(config));
        CTEST_WAIT_DEFAULT(next.isReady());
        CTEST_COMPARE(calls, 2);
    }
    void bindingPolicyChangeSupersedesOlderPeerStart() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer client; CTEST_CHECK(client.requireDeviceBinding(true));
        auto config = options(relay.port(), "registered-client"); config.localEnabled = false; config.hostFiles = false;
        bool armed = true, changed = false;
        connect(&client, &Peer::stateChanged, this, [&] {
            if (!armed) return;
            armed = false; changed = client.requireDeviceBinding(false);
        });
        CTEST_CHECK(!client.start(config)); CTEST_CHECK(changed);
        web_test::processFor(100); CTEST_CHECK(!client.isReady());
        CTEST_CHECK(client.requireDeviceBinding(true)); CTEST_CHECK(client.start(config));
        CTEST_WAIT_DEFAULT(!client.errorString().isEmpty());
        CTEST_CHECK(!client.isReady()); CTEST_COMPARE(client.errorString(), "device_binding_required");
    }

    // Reasserting the same policy during stop is not a replacement request.
    void unchangedBindingPolicyKeepsPeerStart() {
        DeviceAuthenticator verify = [](const QByteArray &credential, DeviceAuthCompletion done) {
            const auto device = credential == "fixture" ? QStringLiteral("registered-client") : QString();
            done({{device.isEmpty() ? QString() : QStringLiteral("alice"), QDateTime::currentDateTimeUtc().addSecs(60)}, device});
        };
        RelayServer relay(verify, RelayServer::DeviceBound); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer client; CTEST_CHECK(client.requireDeviceBinding(true));
        auto config = options(relay.port(), "registered-client", "fixture"); config.localEnabled = false; config.hostFiles = false;
        bool armed = true, accepted = false;
        connect(&client, &Peer::stateChanged, this, [&] {
            if (!armed) return;
            armed = false; accepted = client.requireDeviceBinding(true);
        });
        CTEST_CHECK(client.start(config)); CTEST_CHECK(accepted);
        CTEST_WAIT_DEFAULT(client.isReady()); CTEST_COMPARE(client.accountId(), QString("alice"));
    }

    // A newer client selected by a synchronous stop observer must remain the
    // one authenticated by the relay. No real account or network is involved.
    void peerStartPreservesReentrantNewerClient() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host, client;
        auto hostOptions = options(relay.port(), "host"); hostOptions.localEnabled = false;
        CTEST_CHECK(host.start(hostOptions, [](const auto &peer, const auto &) { return QJsonObject{{"peer", peer}}; }));
        CTEST_WAIT_DEFAULT(host.isReady());
        auto oldOptions = options(relay.port(), "old-client"); oldOptions.localEnabled = false; oldOptions.hostFiles = false;
        auto newOptions = oldOptions; newOptions.peerId = "new-client"; newOptions.name = "new-client";
        bool armed = true, nestedStarted = false;
        connect(&client, &Peer::stateChanged, this, [&] {
            if (!armed) return;
            armed = false; nestedStarted = client.start(newOptions);
        });
        CTEST_CHECK(!client.start(oldOptions)); CTEST_CHECK(nestedStarted);
        CTEST_WAIT_DEFAULT(client.isReady()); CTEST_WAIT_COMPARE(client.peers().size(), 1);
        CTEST_COMPARE(reply(client, "host", {}).value("peer").toString(), QString("new-client"));
    }

    // Pending request completion may itself start the next session. Cleanup of
    // the older session must not clear the replacement's credential or handler.
    void peerStopPreservesSessionStartedByCompletion() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host, client;
        auto hostOptions = options(relay.port(), "host"); hostOptions.localEnabled = false;
        CTEST_CHECK(host.start(hostOptions, [](const auto &peer, const auto &) { return QJsonObject{{"peer", peer}}; }));
        auto oldOptions = options(relay.port(), "old-client"); oldOptions.localEnabled = false; oldOptions.hostFiles = false;
        CTEST_CHECK(client.start(oldOptions)); CTEST_WAIT_DEFAULT(host.isReady() && client.isReady());
        auto newOptions = oldOptions; newOptions.peerId = "new-client"; newOptions.name = "new-client";
        bool nestedStarted = false;
        const auto requestId = client.request("host", {});
        connect(&client, &Peer::completed, this, [&](const QString &id, const QJsonObject &, const QString &) {
            if (id == requestId) nestedStarted = client.start(newOptions);
        });
        client.stop(); CTEST_CHECK(nestedStarted);
        CTEST_WAIT_DEFAULT(client.isReady()); CTEST_WAIT_COMPARE(client.peers().size(), 1);
        CTEST_COMPARE(reply(client, "host", {}).value("peer").toString(), QString("new-client"));
    }

    // A direct observer may own and destroy the peer during a stop signal.
    void peerStartAllowsDestructionDuringStop() {
        auto *peer = new Peer; QPointer<Peer> alive(peer);
        connect(peer, &Peer::stateChanged, this, [&] { if (peer) { auto *old = peer; peer = nullptr; delete old; } });
        const auto config = options(1, "client");
        CTEST_CHECK(!peer->start(config)); CTEST_CHECK(alive.isNull());
    }

    // Reopening while the old connection emits disconnected must keep a newer
    // endpoint selected by that observer rather than install the older URL.
    void socketReopenPreservesNewerEndpoint() {
        WebSocketServer oldServer, newServer;
        CTEST_CHECK(oldServer.listen(Address::loopback(), 0, {}));
        CTEST_CHECK(newServer.listen(Address::loopback(), 0, {}));
        const QUrl oldUrl(QString("ws://127.0.0.1:%1").arg(oldServer.serverPort()));
        const QUrl newUrl(QString("ws://127.0.0.1:%1").arg(newServer.serverPort()));
        WebSocket socket; web_test::SignalRecorder oldConnections(&oldServer, &WebSocketServer::newConnection);
        web_test::SignalRecorder newConnections(&newServer, &WebSocketServer::newConnection);
        socket.open(oldUrl); CTEST_WAIT_DEFAULT(socket.state() == ii::network::SocketState::connected);
        CTEST_WAIT_COMPARE(oldConnections.size(), 1);
        bool armed = true;
        connect(&socket, &WebSocket::disconnected, this, [&] { if (armed) { armed = false; socket.open(newUrl); } });
        socket.open(oldUrl);
        CTEST_WAIT_DEFAULT(!armed && socket.state() == ii::network::SocketState::connected);
        CTEST_WAIT_COMPARE(newConnections.size(), 1); CTEST_COMPARE(oldConnections.size(), 1);
    }

    // A close/abort request during the old disconnect cancels the outer open.
    void socketReopenHonoursAbortDuringDisconnect() {
        WebSocketServer server; CTEST_CHECK(server.listen(Address::loopback(), 0, {}));
        const QUrl url(QString("ws://127.0.0.1:%1").arg(server.serverPort()));
        WebSocket socket; web_test::SignalRecorder connections(&server, &WebSocketServer::newConnection);
        socket.open(url); CTEST_WAIT_DEFAULT(socket.state() == ii::network::SocketState::connected);
        CTEST_WAIT_COMPARE(connections.size(), 1);
        bool armed = true;
        connect(&socket, &WebSocket::disconnected, this, [&] { if (armed) { armed = false; socket.abort(); } });
        socket.open(url); web_test::processFor(100);
        CTEST_CHECK(!armed); CTEST_COMPARE(socket.state(), ii::network::SocketState::closed);
        CTEST_COMPARE(connections.size(), 1);
    }

    // A failed connection may be replaced in the error observer. Its retired
    // disconnected event must not be delivered as the new socket's event.
    void socketErrorDoesNotDisconnectReplacement() {
        WebSocketServer server; CTEST_CHECK(server.listen(Address::loopback(), 0, {}));
        const QUrl url(QString("ws://127.0.0.1:%1").arg(server.serverPort()));
        WebSocket socket; bool armed = true; int retiredDisconnects = 0;
        connect(&socket, &WebSocket::errorOccurred, this, [&] { if (armed) { armed = false; socket.open(url); } });
        connect(&socket, &WebSocket::disconnected, this, [&] { if (!armed) ++retiredDisconnects; });
        socket.open(QUrl("invalid://fixture"));
        CTEST_WAIT_DEFAULT(!armed && socket.state() == ii::network::SocketState::connected);
        CTEST_COMPARE(retiredDisconnects, 0);
    }

    // A verified device may have independent, non-host application sessions.
    // Their responses remain tied to sockets; host identity stays exclusive.
    void deviceBoundRelayKeepsConcurrentClientSessionsIndependent() {
        DeviceAuthenticator auth = [](const QByteArray &credential, DeviceAuthCompletion done) {
            const QString device = credential == "host-token" ? "registered-host"
                : credential == "client-token" ? "registered-client"
                : credential == "other-token" ? "other-device" : QString();
            done({{device.isEmpty() ? QString() : QStringLiteral("alice"), QDateTime::currentDateTimeUtc().addSecs(60)}, device});
        };
        RelayServer relay(auth, RelayServer::DeviceBound); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host, first, second;
        CTEST_CHECK(host.requireDeviceBinding(true)); CTEST_CHECK(first.requireDeviceBinding(true));
        CTEST_CHECK(second.requireDeviceBinding(true));
        auto hostOptions = options(relay.port(), "registered-host", "host-token"); hostOptions.localEnabled = false;
        auto clientOptions = options(relay.port(), "registered-client", "client-token");
        clientOptions.localEnabled = false; clientOptions.hostFiles = false;
        CTEST_CHECK(host.start(hostOptions, [](const auto &peer, const auto &payload) {
            return QJsonObject{{"ok", true}, {"peer", peer}, {"value", payload.value("value")}};
        }));
        CTEST_WAIT_DEFAULT(host.isReady());
        CTEST_CHECK(first.start(clientOptions)); CTEST_WAIT_DEFAULT(first.isReady());
        CTEST_CHECK(second.start(clientOptions));
        CTEST_WAIT_VERIFY(second.isReady() || !second.errorString().isEmpty(), 5000);
        CTEST_CHECK_MESSAGE(second.isReady(), qPrintable(second.errorString()));
        CTEST_WAIT_COMPARE(first.peers().size(), 1); CTEST_WAIT_COMPARE(second.peers().size(), 1);

        web_test::SignalRecorder firstReplies(&first, &Peer::completed), secondReplies(&second, &Peer::completed);
        const auto firstId = first.request("registered-host", {{"value", "first"}});
        const auto secondId = second.request("registered-host", {{"value", "second"}});
        CTEST_CHECK(!firstId.isEmpty() && !secondId.isEmpty());
        CTEST_WAIT_DEFAULT(firstReplies.size() == 1 && secondReplies.size() == 1);
        CTEST_COMPARE(firstReplies[0][0].toString(), firstId);
        CTEST_COMPARE(secondReplies[0][0].toString(), secondId);
        CTEST_COMPARE(firstReplies[0][1].toJsonObject().value("value").toString(), "first");
        CTEST_COMPARE(secondReplies[0][1].toJsonObject().value("value").toString(), "second");
        CTEST_COMPARE(firstReplies[0][1].toJsonObject().value("peer").toString(), "registered-client");
        CTEST_COMPARE(secondReplies[0][1].toJsonObject().value("peer").toString(), "registered-client");
        first.stop();
        CTEST_CHECK(second.isReady());
        CTEST_COMPARE(reply(second, "registered-host", {{"value", "after-stop"}}).value("value").toString(), "after-stop");

        // Neither another verified device nor a host role may reuse this ID.
        Peer wrongDevice; auto wrong = clientOptions; wrong.credential = "other-token";
        CTEST_CHECK(wrongDevice.start(wrong)); CTEST_WAIT_DEFAULT(!wrongDevice.errorString().isEmpty());
        CTEST_CHECK(!wrongDevice.isReady());
        Peer promoted; auto hostConflict = clientOptions; hostConflict.hostFiles = true;
        CTEST_CHECK(promoted.start(hostConflict)); CTEST_WAIT_DEFAULT(!promoted.errorString().isEmpty());
        CTEST_CHECK(!promoted.isReady());
        Peer duplicateHost; auto duplicate = hostOptions;
        CTEST_CHECK(duplicateHost.start(duplicate)); CTEST_WAIT_DEFAULT(!duplicateHost.errorString().isEmpty());
        CTEST_CHECK(!duplicateHost.isReady());
    }

    // Account-only relays retain their existing exclusive peer registration.
    void accountOnlyRelayStillRejectsDuplicateClients() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer first, second; auto config = options(relay.port(), "same-client");
        config.localEnabled = false; config.hostFiles = false;
        CTEST_CHECK(first.start(config)); CTEST_WAIT_DEFAULT(first.isReady());
        CTEST_CHECK(second.start(config)); CTEST_WAIT_DEFAULT(!second.errorString().isEmpty());
        CTEST_CHECK(!second.isReady()); CTEST_COMPARE(second.errorString(), "duplicate_peer");
    }

    // In device-bound mode a valid account session must not register a
    // different device's id, even if that device belongs to the same account.
    void relayRejectsAnImpersonatedAccountDevice() {
        DeviceAuthenticator auth = [](const QByteArray &credential, DeviceAuthCompletion done) {
            const QString device = credential == "host-token" ? "registered-host"
                : credential == "client-token" ? "registered-client" : QString();
            done({{device.isEmpty() ? QString() : QStringLiteral("alice"), QDateTime::currentDateTimeUtc().addSecs(60)}, device});
        };
        RelayServer relay(auth, RelayServer::DeviceBound); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer attacker; auto bad = options(relay.port(), "registered-host", "client-token"); bad.localEnabled = false;
        CTEST_CHECK(attacker.start(bad)); CTEST_WAIT_DEFAULT(!attacker.errorString().isEmpty());
        CTEST_CHECK(!attacker.isReady()); attacker.stop();
        Peer host, client;
        CTEST_CHECK(host.requireDeviceBinding(true)); CTEST_CHECK(client.requireDeviceBinding(true));
        auto hostOptions = options(relay.port(), "registered-host", "host-token"); hostOptions.localEnabled = false;
        auto clientOptions = options(relay.port(), "registered-client", "client-token");
        clientOptions.localEnabled = false; clientOptions.hostFiles = false;
        CTEST_CHECK(host.start(hostOptions, [](const auto &, const auto &) { return QJsonObject{{"ok", true}}; }));
        CTEST_CHECK(client.start(clientOptions));
        CTEST_WAIT_DEFAULT(host.isReady() && client.isReady()); CTEST_WAIT_COMPARE(client.peers().size(), 1);
        CTEST_CHECK(reply(client, "registered-host", {}).value("ok").toBool());
    }
    // Account-only relays must not be accepted as the managed, device-bound
    // service even though they authenticate the correct account subject.
    void managedClientRejectsAnAccountOnlyRelay() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer client; CTEST_CHECK(client.requireDeviceBinding(true));
        auto config = options(relay.port(), "client"); config.localEnabled = false; config.hostFiles = false;
        CTEST_CHECK(client.start(config)); CTEST_WAIT_DEFAULT(!client.errorString().isEmpty());
        CTEST_CHECK(!client.isReady()); CTEST_COMPARE(client.errorString(), "device_binding_required");
    }
    // Account verification can fail during an outage even when the same
    // device session becomes valid again. No request is authorized while the
    // verifier refuses it; the managed peer must recover without a new URL or
    // another call to start. The fixture owns both peers and the loopback relay.
    void managedPeerRecoversWhenAccountVerificationReturns() {
        bool available = false; int attempts = 0;
        DeviceAuthenticator verify = [&](const QByteArray &credential, DeviceAuthCompletion done) {
            ++attempts;
            if (!available || credential != "client-token") { done({}); return; }
            done({{"alice", QDateTime::currentDateTimeUtc().addSecs(60)}, "registered-client"});
        };
        RelayServer relay(verify, RelayServer::DeviceBound); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer client; CTEST_CHECK(client.requireDeviceBinding(true));
        auto config = options(relay.port(), "registered-client", "client-token");
        config.localEnabled = false; config.hostFiles = false;
        CTEST_CHECK(client.start(config));
        CTEST_WAIT_DEFAULT(!client.errorString().isEmpty()); CTEST_CHECK(!client.isReady());
        web_test::processFor(1300); CTEST_CHECK(!client.isReady());
        available = true;
        CTEST_WAIT_VERIFY(client.isReady(), 7000);
        CTEST_CHECK(attempts >= 2); CTEST_COMPARE(client.accountId(), "alice");
        CTEST_CHECK(client.errorString().isEmpty());
    }
    void peerIdleDeadlineRetiresAfterRequest() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer peer; auto config = options(relay.port(), "idle-peer"); config.localEnabled = false;
        CTEST_CHECK(peer.start(config)); CTEST_WAIT_DEFAULT(peer.isReady());
        auto *timer = peer.findChild<QTimer *>(QStringLiteral("Peer.deadline"), Qt::FindDirectChildrenOnly);
        CTEST_CHECK(timer); CTEST_CHECK(timer->isSingleShot()); CTEST_CHECK(!timer->isActive());
        web_test::SignalRecorder completed(&peer, &Peer::completed);
        const auto request = peer.request("missing-host", {}); CTEST_CHECK(!request.isEmpty()); CTEST_CHECK(timer->isActive());
        CTEST_WAIT_COMPARE(completed.size(), 1); CTEST_CHECK(!timer->isActive());
    }
    void peerMayBeDestroyedByCompletion() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        auto *peer = new Peer; QPointer<Peer> alive(peer);
        auto config = options(relay.port(), "retiring-peer"); config.localEnabled = false;
        CTEST_CHECK(peer->start(config)); CTEST_WAIT_DEFAULT(peer->isReady());
        connect(peer, &Peer::completed, this, [peer] { delete peer; });
        CTEST_CHECK(!peer->request("missing-host", {}).isEmpty());
        CTEST_WAIT_DEFAULT(alive.isNull());
    }
    void relayTracksOnlyLiveDeadlinesAndHeartbeats() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        auto *deadline = relay.findChild<QTimer *>(QStringLiteral("RelayServer.deadline"), Qt::FindDirectChildrenOnly);
        auto *heartbeat = relay.findChild<QTimer *>(QStringLiteral("RelayServer.heartbeat"), Qt::FindDirectChildrenOnly);
        CTEST_CHECK(deadline); CTEST_CHECK(deadline->isSingleShot()); CTEST_CHECK(!deadline->isActive());
        CTEST_CHECK(heartbeat); CTEST_CHECK(!heartbeat->isActive());
        Peer peer; auto config = options(relay.port(), "heartbeat-peer"); config.localEnabled = false;
        CTEST_CHECK(peer.start(config)); CTEST_WAIT_DEFAULT(peer.isReady());
        CTEST_CHECK(deadline->isActive()); CTEST_CHECK(heartbeat->isActive());
        peer.stop(); CTEST_WAIT_DEFAULT(!deadline->isActive() && !heartbeat->isActive());
        Peer another; config.peerId = "stopping-peer";
        CTEST_CHECK(another.start(config)); CTEST_WAIT_DEFAULT(another.isReady());
        CTEST_CHECK(heartbeat->isActive()); relay.stop();
        CTEST_CHECK(!deadline->isActive() && !heartbeat->isActive());
    }
    void reopeningCanDestroyTheSocketFromDisconnect() {
        WebSocketServer server; CTEST_CHECK(server.listen(Address::loopback(), 0, {}));
        auto *socket = new WebSocket; QPointer<WebSocket> alive(socket);
        const QUrl endpoint(QString("ws://127.0.0.1:%1").arg(server.serverPort()));
        socket->open(endpoint);
        CTEST_WAIT_DEFAULT(socket->state() == ii::network::SocketState::connected);
        connect(socket, &WebSocket::disconnected, this, [socket] { delete socket; });
        socket->open(endpoint);
        CTEST_CHECK(alive.isNull());
    }
    void hostNameDialUsesReachableAddress() {
        WebSocketServer server; CTEST_CHECK(server.listen(Address::loopback(), 0, {}));
        WebSocket socket; web_test::SignalRecorder connected(&socket, &WebSocket::connected);
        socket.open(QUrl(QString("ws://localhost:%1").arg(server.serverPort())));
        CTEST_WAIT_COMPARE_TIMEOUT(connected.size(), 1, 5000);
    }
    void cancelledQueuedOpenStaysClosed() {
        WebSocketServer server; CTEST_CHECK(server.listen(Address::loopback(), 0, {}));
        WebSocket socket; web_test::SignalRecorder accepted(&server, &WebSocketServer::newConnection);
        web_test::SignalRecorder connected(&socket, &WebSocket::connected);
        socket.open(QUrl(QString("ws://127.0.0.1:%1").arg(server.serverPort())));
        socket.abort(); web_test::processFor(100);
        CTEST_COMPARE(socket.state(), ii::network::SocketState::closed);
        CTEST_COMPARE(connected.size(), 0); CTEST_COMPARE(accepted.size(), 0);
    }
    void privatePresentationsDoNotConsumePublicPagination() {
        QTemporaryDir root(testDirectory() + "/presentation-share-XXXXXX"); CTEST_CHECK(root.isValid());
        for (int i = 0; i < 270; ++i) {
            QFile document(root.filePath(QString(".asset-%1.iisacc-preview").arg(i)));
            CTEST_CHECK(document.open(QIODevice::WriteOnly)); document.write("private derived fixture");
        }
        for (const auto &name : {"public.txt", ".public-hidden"}) {
            QFile original(root.filePath(name)); CTEST_CHECK(original.open(QIODevice::WriteOnly)); original.write("original");
        }
        FileShare share(root.path());
        const auto listed = share.handle({{"op", "list"}, {"path", ""}});
        CTEST_CHECK(listed.value("ok").toBool()); CTEST_COMPARE(listed.value("entries").toArray().size(), 2);
        CTEST_CHECK(listed.value("nextCursor").toString().isEmpty());
        CTEST_CHECK(!share.handle({{"op", "stat"}, {"path", ".asset-0.iisacc-preview"}}).value("ok").toBool());
        CTEST_CHECK(!share.handle({{"op", "write"}, {"path", "public.txt.iisacc.json"}, {"data", ""}}).value("ok").toBool());
        CTEST_CHECK(share.handle({{"op", "stat"}, {"path", "public.txt"}}).value("ok").toBool());
        CTEST_CHECK(share.handle({{"op", "write"}, {"path", "uploaded.txt"}, {"data", "cHVibGlzaGVk"}}).value("ok").toBool());
        CTEST_CHECK(iiFileProvider::native::Presentation::waitForIdle(std::chrono::seconds(15)));
        const auto uploaded = iiFileProvider::native::Presentation::load(std::filesystem::path(root.filePath("uploaded.txt").toStdU16String()));
        CTEST_CHECK(uploaded); CTEST_COMPARE(uploaded->details.size, std::uint64_t(9));
    }
    void localFirstAndSameAccountOnly() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host, client, stranger;
        CTEST_CHECK(host.start(options(relay.port(), "host"), [](const auto &sender, const auto &p) {
            return QJsonObject{{"ok", true}, {"sender", sender}, {"echo", p}};
        }));
        CTEST_CHECK(client.start(options(relay.port(), "client")));
        CTEST_CHECK(stranger.start(options(relay.port(), "stranger", "bob")));
        CTEST_WAIT_DEFAULT(host.isReady() && client.isReady() && stranger.isReady());
        CTEST_WAIT_COMPARE(client.peers().size(), 1);
        CTEST_COMPARE(stranger.peers().size(), 0);
        QString route;
        auto result = reply(client, "host", {{"value", "nearby"}}, &route);
        CTEST_COMPARE(result.value("sender").toString(), "client");
        CTEST_COMPARE(result.value("echo").toObject().value("value").toString(), "nearby");
        CTEST_COMPARE(route, "local");
        CTEST_CHECK(!reply(stranger, "host", {}).value("ok").toBool());
    }
    void remoteRelayAndUnreachableLanFallback() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        for (bool local : {false, true}) {
            Peer host, client;
            auto o = options(relay.port(), "host"); o.localEnabled = local;
            // A deliberately unavailable loopback address makes the local path fail.
            o.localAddresses = {"127.0.0.2"};
            CTEST_CHECK(host.start(o, [](const auto &, const auto &) { return QJsonObject{{"ok", true}, {"data", "remote"}}; }));
            CTEST_CHECK(client.start(options(relay.port(), "client")));
            CTEST_WAIT_DEFAULT(host.isReady() && client.isReady());
            CTEST_WAIT_COMPARE(client.peers().size(), 1);
            QString route;
            CTEST_COMPARE(reply(client, "host", {}, &route).value("data").toString(), "remote");
            CTEST_COMPARE(route, "remote");
        }
    }
    // An internet transfer may take longer than the legacy relay's fixed
    // fifteen-second route lifetime. The peer's explicit deadline must remain
    // authoritative while the server bounds its own retained route.
    void relayHonoursLongerPeerDeadline() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host, client;
        auto hostOptions = options(relay.port(), "slow-host"); hostOptions.localEnabled = false;
        auto clientOptions = options(relay.port(), "slow-client");
        clientOptions.localEnabled = false; clientOptions.hostFiles = false; clientOptions.requestTimeoutMs = 22000;
        int calls = 0;
        CTEST_CHECK(host.start(hostOptions, [&](const auto &, const auto &) {
            ++calls; web_test::processFor(16500);
            return QJsonObject{{"ok", true}, {"value", "delayed"}};
        }));
        CTEST_CHECK(client.start(clientOptions));
        CTEST_WAIT_DEFAULT(host.isReady() && client.isReady()); CTEST_WAIT_COMPARE(client.peers().size(), 1);
        web_test::SignalRecorder completed(&client, &Peer::completed);
        const auto id = client.request("slow-host", {});
        CTEST_WAIT_VERIFY(!completed.isEmpty(), 26000);
        CTEST_COMPARE(completed.size(), 1); CTEST_COMPARE(completed[0][0].toString(), id);
        CTEST_CHECK(completed[0][1].toJsonObject().value("ok").toBool());
        CTEST_COMPARE(completed[0][1].toJsonObject().value("value").toString(), QString("delayed"));
        CTEST_COMPARE(completed[0][2].toString(), QString("remote")); CTEST_COMPARE(calls, 1);
    }
    // Older senders omit the new lifetime; malformed or unbounded values must
    // be rejected before a request is delivered to the host.
    void relayValidatesRequestedDeadline() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        auto *deadline = relay.findChild<QTimer *>(QStringLiteral("RelayServer.deadline"), Qt::FindDirectChildrenOnly);
        CTEST_CHECK(deadline);
        Peer host; auto hostOptions = options(relay.port(), "timeout-host"); hostOptions.localEnabled = false;
        int calls = 0; int observed = -1;
        CTEST_CHECK(host.start(hostOptions, [&](const auto &, const auto &) {
            ++calls; web_test::processFor(50); observed = deadline->remainingTime();
            return QJsonObject{{"ok", true}};
        }));
        CTEST_WAIT_DEFAULT(host.isReady());
        int sequence = 0;
        const auto attempt = [&](const QJsonValue &lifetime, bool present, bool accepted) {
            WebSocket client; bool connected = false, registered = false, responseSeen = false;
            QJsonObject response;
            const auto send = [&](const QJsonObject &message) {
                client.sendTextMessage(QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact)));
            };
            connect(&client, &WebSocket::connected, &client, [&] {
                connected = true; send({{"type", "auth"}, {"credential", "alice"}});
            });
            connect(&client, &WebSocket::textMessageReceived, &client, [&](const QString &text) {
                const auto message = QJsonDocument::fromJson(text.toUtf8()).object();
                if (message.value("type") == "authenticated")
                    send({{"type", "register"}, {"peerId", QString("raw-%1").arg(++sequence)},
                          {"service", "files"}, {"host", false}});
                else if (message.value("type") == "registered" && !registered) {
                    registered = true;
                    QJsonObject request{{"type", "request"}, {"id", "case"}, {"peerId", "timeout-host"}, {"payload", QJsonObject{}}};
                    if (present) request.insert("timeoutMs", lifetime);
                    send(request);
                } else if (message.value("type") == "response") {
                    response = message.value("result").toObject(); responseSeen = true;
                }
            });
            client.open(QUrl(QString("ws://127.0.0.1:%1").arg(relay.port())));
            CTEST_WAIT_VERIFY(responseSeen || (connected && registered && client.state() == ii::network::SocketState::closed), 5000);
            if (accepted) CTEST_CHECK(responseSeen && response.value("ok").toBool());
            else CTEST_CHECK(!responseSeen && client.state() == ii::network::SocketState::closed);
        };
        attempt({}, false, true); CTEST_CHECK(observed > 12000 && observed <= 15000);
        attempt(2000, true, true); CTEST_CHECK(observed > 1000 && observed <= 2000);
        for (const QJsonValue &value : {QJsonValue(0), QJsonValue(-1), QJsonValue(120001), QJsonValue(1.5),
                                       QJsonValue("2000"), QJsonValue(QJsonValue::Null), QJsonValue(true)})
            attempt(value, true, false);
        CTEST_COMPARE(calls, 2);
    }
    void rejectsCredentialsAndUnsafeTransport() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer p;
        auto o = options(relay.port(), "invalid", "invalid");
        CTEST_CHECK(p.start(o));
        CTEST_WAIT_DEFAULT(!p.errorString().isEmpty());
        CTEST_CHECK(!p.isReady());
        o.relayUrl = QUrl("ws://192.168.1.1:5000");
        CTEST_CHECK(!p.start(o));
        RelayServer unsafe(accounts());
        CTEST_CHECK(!unsafe.listen(Address::any()));
        o = options(relay.port(), "unsafe"); o.listenAddress = Address::any();
        CTEST_CHECK(!p.start(o));
    }
    void expiredAuthorityAndStoppedHostDisappear() {
        bool valid = true;
        RelayServer relay([&](const auto &, AuthCompletion done) {
            done({valid ? "alice" : QString(), QDateTime::currentDateTimeUtc().addMSecs(800)});
        });
        CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host, client;
        CTEST_CHECK(host.start(options(relay.port(), "host")));
        CTEST_CHECK(client.start(options(relay.port(), "client")));
        CTEST_WAIT_DEFAULT(host.isReady() && client.isReady());
        CTEST_WAIT_COMPARE(client.peers().size(), 1);
        host.stop();
        CTEST_WAIT_COMPARE(client.peers().size(), 0);
        valid = false;
        CTEST_WAIT_VERIFY(!client.isReady(), 2000);
    }
    void localListenerRejectsUnauthenticatedRequests() {
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host; int calls = 0;
        CTEST_CHECK(host.start(options(relay.port(), "host"), [&](const auto &, const auto &) { ++calls; return QJsonObject{{"ok", true}}; }));
        CTEST_WAIT_DEFAULT(host.isReady());
        WebSocket attack;
        connect(&attack, &WebSocket::connected, &attack, [&] {
            attack.sendTextMessage(R"({"type":"request","id":"attack","payload":{"op":"read","path":"secret"}})");
        });
        attack.open(QUrl(QString("ws://127.0.0.1:%1").arg(host.localPort())));
        web_test::processFor(200);
        CTEST_COMPARE(calls, 0);
        CTEST_CHECK(attack.state() == ii::network::SocketState::closed || attack.state() == ii::network::SocketState::failed);
    }
    void filesAreBoundedAndConfined() {
        QTemporaryDir root(testDirectory() + "/share-XXXXXX"), outside(testDirectory() + "/outside-XXXXXX");
        CTEST_CHECK(root.isValid() && outside.isValid());
        FileShare share(root.path());
        const QByteArray data(700000, 'x');
        QFile file(root.filePath("large.bin")); CTEST_CHECK(file.open(QIODevice::WriteOnly));
        CTEST_COMPARE(file.write(data), data.size()); file.close();
        QByteArray received;
        while (received.size() < data.size()) {
            auto result = share.handle({{"op", "read"}, {"path", "large.bin"}, {"offset", QString::number(received.size())}});
            CTEST_CHECK(result.value("ok").toBool());
            auto chunk = QByteArray::fromBase64(result.value("data").toString().toLatin1());
            CTEST_CHECK(chunk.size() <= FileShare::ChunkBytes); CTEST_CHECK(!chunk.isEmpty()); received += chunk;
        }
        CTEST_COMPARE(received, data);
        const auto oldVersion = share.handle({{"op", "stat"}, {"path", "large.bin"}}).value("version");
        CTEST_CHECK(file.open(QIODevice::Append)); file.write("changed"); file.close();
        CTEST_COMPARE(share.handle({{"op", "read"}, {"path", "large.bin"}, {"version", oldVersion}}).value("error").toString(), "file_changed");
        for (const QString &path : {"../secret", "/etc/passwd", "./large.bin", "a//b", "a\\b", "a:b"})
            CTEST_CHECK(!share.handle({{"op", "read"}, {"path", path}}).value("ok").toBool());
        CTEST_CHECK(QFile::link(outside.path(), root.filePath("link")));
        CTEST_CHECK(!share.handle({{"op", "list"}, {"path", "link"}}).value("ok").toBool());
        CTEST_CHECK(share.handle({{"op", "write"}, {"path", "new.txt"}, {"data", "aGVsbG8="}}).value("ok").toBool());
        CTEST_CHECK(!share.handle({{"op", "write"}, {"path", "new.txt"}, {"data", "Y2hhbmdlZA=="}}).value("ok").toBool());
        CTEST_COMPARE(share.handle({{"op", "read"}, {"path", "new.txt"}}).value("data").toString(), "aGVsbG8=");
        CTEST_CHECK(share.handle({{"op", "mkdir"}, {"path", QString::fromUtf8("자료")}}).value("ok").toBool());
        CTEST_CHECK(share.handle({{"op", "write"}, {"path", QString::fromUtf8("자료/내용.txt")}, {"data", "aGVsbG8="}}).value("ok").toBool());
        CTEST_COMPARE(share.handle({{"op", "read"}, {"path", QString::fromUtf8("자료/내용.txt")}}).value("data").toString(), "aGVsbG8=");
        const auto listed = share.handle({{"op", "list"}, {"path", QString::fromUtf8("자료")}});
        CTEST_CHECK(listed.value("ok").toBool()); CTEST_COMPARE(listed.value("entries").toArray().size(), 1);
        QFile lease(root.filePath(".iisacc-temporary.lock")); CTEST_CHECK(lease.open(QIODevice::WriteOnly)); lease.close();
        QFile nestedLease(root.filePath(QString::fromUtf8("자료/.iisacc-temporary.lock"))); CTEST_CHECK(nestedLease.open(QIODevice::WriteOnly)); nestedLease.close();
        for (const auto &entry : share.handle({{"op", "list"}}).value("entries").toArray())
            CTEST_CHECK(entry.toObject().value("name") != ".iisacc-temporary.lock");
        CTEST_COMPARE(share.handle({{"op", "list"}, {"path", QString::fromUtf8("자료")}}).value("entries").toArray().size(), 1);
        for (const auto &reserved : {QString(".iisacc-temporary.lock"), QString::fromUtf8("자료/.iisacc-temporary.lock")})
            for (const auto &operation : {"read", "stat", "write", "mkdir", "remove"})
                CTEST_CHECK(!share.handle({{"op", operation}, {"path", reserved}, {"data", "aGVsbG8="}}).value("ok").toBool());
        CTEST_CHECK(QFileInfo::exists(lease.fileName()) && QFileInfo(lease.fileName()).size() == 0);
        CTEST_CHECK(QFileInfo::exists(nestedLease.fileName()) && QFileInfo(nestedLease.fileName()).size() == 0);
        bool available = false;
        FileShare guarded(root.path(), [&] { return available; });
        CTEST_CHECK(!guarded.handle({{"op", "list"}}).value("ok").toBool());
        CTEST_CHECK(!share.handle({{"op", "read"}, {"path", "large.bin"}, {"offset", "-1"}}).value("ok").toBool());
    }
    void sessionVerifierIsolatesCookiesAndRejectsRedirect() {
        TestTcpServer http; CTEST_CHECK(http.listen(Address::loopback()));
        QList<QByteArray> seen;
        connect(&http, &TestTcpServer::newConnection, &http, [&] {
            auto *s = http.nextPendingConnection();
            connect(s, &TestTcpSocket::readyRead, s, [&, s] {
                const auto bytes = s->readAll(); if (!bytes.contains("\r\n\r\n")) return;
                seen.append(bytes);
                if (bytes.toLower().contains("cookie: redirect")) {
                    s->write("HTTP/1.1 302 Found\r\nLocation: /elsewhere\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    s->disconnectFromHost(); return;
                }
                const bool alice = bytes.toLower().contains("cookie: alice");
                QByteArray body = alice ? R"({"data":{"accountSession":{"account":{"sub":"verified-alice"}}}})" : R"({"data":{"accountSession":{"account":null}}})";
                if (bytes.toLower().contains("cookie: partial")) body = R"({"data":{"accountSession":{"account":{"sub":"forged"}}},"errors":[{"message":"Failed"}]})";
                s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nSet-Cookie: injected=secret\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                s->disconnectFromHost();
            });
            connect(s, &TestTcpSocket::disconnected, s, &QObject::deleteLater);
        });
        SessionAuthenticator auth(QUrl(QString("http://127.0.0.1:%1/Account/GraphQL").arg(http.serverPort())));
        QList<Principal> verified;
        auth.authenticate("alice", [&](Principal p) { verified.append(p); });
        CTEST_WAIT_COMPARE(verified.size(), 1);
        CTEST_COMPARE(verified[0].accountId, "verified-alice");
        CTEST_CHECK(seen[0].startsWith("POST /Account/GraphQL "));
        const auto input = QJsonDocument::fromJson(seen[0].mid(seen[0].indexOf("\r\n\r\n") + 4)).object();
        CTEST_COMPARE(input.value("query").toString(), QString("query AccountSession { accountSession { account { sub } } }"));
        auth.authenticate("bob", [&](Principal p) { verified.append(p); });
        CTEST_WAIT_COMPARE(verified.size(), 2);
        CTEST_CHECK(verified[1].accountId.isEmpty());
        CTEST_CHECK(!seen[1].contains("injected"));
        auth.authenticate("redirect", [&](Principal p) { verified.append(p); });
        CTEST_WAIT_COMPARE(verified.size(), 3);
        CTEST_CHECK(verified[2].accountId.isEmpty());
        CTEST_COMPARE(seen.size(), 3);
        auth.authenticate("partial", [&](Principal p) { verified.append(p); });
        CTEST_WAIT_COMPARE(verified.size(), 4);
        CTEST_CHECK(verified[3].accountId.isEmpty());
    }
    void deviceSessionVerifierUsesOnlyTheAuthorityResponse() {
        TestTcpServer http; CTEST_CHECK(http.listen(Address::loopback()));
        QList<QByteArray> seen;
        connect(&http, &TestTcpServer::newConnection, &http, [&] {
            auto *socket = http.nextPendingConnection();
            connect(socket, &TestTcpSocket::readyRead, socket, [&, socket] {
                const auto bytes = socket->readAll(); if (!bytes.contains("\r\n\r\n")) return;
                seen.append(bytes);
                const QByteArray body = bytes.toLower().contains("cookie: valid")
                    ? R"({"data":{"appSession":{"account":{"sub":"verified"},"device":{"id":"registered-device"}}}})"
                    : R"({"data":{"appSession":{"account":{"sub":"verified"},"device":null}}})";
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: "
                    + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
            connect(socket, &TestTcpSocket::disconnected, socket, &QObject::deleteLater);
        });
        SessionAuthenticator auth(QUrl(QString("http://127.0.0.1:%1/Account/GraphQL").arg(http.serverPort())));
        QList<DevicePrincipal> verified;
        auth.authenticateDevice("valid", [&](DevicePrincipal p) { verified.append(p); });
        CTEST_WAIT_COMPARE(verified.size(), 1);
        CTEST_COMPARE(verified[0].account.accountId, "verified"); CTEST_COMPARE(verified[0].deviceId, "registered-device");
        const auto query = QJsonDocument::fromJson(seen[0].mid(seen[0].indexOf("\r\n\r\n") + 4)).object().value("query").toString();
        CTEST_CHECK(query.contains("appSession(input: {intent: relay})"));
        auth.authenticateDevice("invalid", [&](DevicePrincipal p) { verified.append(p); });
        CTEST_WAIT_COMPARE(verified.size(), 2);
        CTEST_CHECK(verified[1].account.accountId.isEmpty()); CTEST_CHECK(verified[1].deviceId.isEmpty());
    }
    void tlsLocalPinAndRelayTrust() {
        TlsConfiguration tls;
        tls.policy.identity.certificate_chain_file = (testDirectory() + "/test-cert.pem").toStdString();
        tls.policy.identity.private_key_file = (testDirectory() + "/test-key.pem").toStdString();
        RelayServer relay(accounts()); CTEST_CHECK(relay.listen(Address::loopback(), 0, tls));
        auto o = options(relay.port(), "host"); o.relayUrl.setScheme("wss");
        Peer untrusted;
        CTEST_CHECK(untrusted.start(o));
        CTEST_WAIT_DEFAULT(!untrusted.errorString().isEmpty()); CTEST_CHECK(!untrusted.isReady()); untrusted.stop();
        o.relayTls.policy.ca_file = (testDirectory() + "/test-ca.pem").toStdString(); o.localTls = tls;
        Peer host, client;
        CTEST_CHECK(host.start(o, [](const auto &, const auto &) { return QJsonObject{{"ok", true}, {"tls", true}}; }));
        o.peerId = "client"; o.hostFiles = false;
        CTEST_CHECK(client.start(o));
        CTEST_WAIT_MESSAGE_DEFAULT(host.isReady() && client.isReady(), qPrintable(host.errorString() + " / " + client.errorString()));
        CTEST_WAIT_COMPARE(client.peers().size(), 1);
        QString route;
        CTEST_CHECK(reply(client, "host", {}, &route).value("tls").toBool());
        CTEST_COMPARE(route, "local");
    }
};
int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    if (argc > 2) {
        std::cerr << "Expected a case name or --offline" << std::endl;
        return 1;
    }
    const std::string_view selection = argc == 2 ? argv[1] : "";
    const bool offline = selection == "--offline";
    web_test::CTestRunner runner(offline ? std::string_view{} : selection);
    HostingTests tests;
    runner.run("stopAndTransportFailuresStayLocal", [&] { tests.stopAndTransportFailuresStayLocal(); });
    if (!offline)
        runner.run("verifierFailureIsConfinedToItsRequest", [&] { tests.verifierFailureIsConfinedToItsRequest(); });
    if (!offline)
        runner.run("bindingPolicyChangeSupersedesOlderPeerStart", [&] { tests.bindingPolicyChangeSupersedesOlderPeerStart(); });
    if (!offline)
        runner.run("unchangedBindingPolicyKeepsPeerStart", [&] { tests.unchangedBindingPolicyKeepsPeerStart(); });
    if (!offline)
        runner.run("peerStartPreservesReentrantNewerClient", [&] { tests.peerStartPreservesReentrantNewerClient(); });
    if (!offline)
        runner.run("peerStopPreservesSessionStartedByCompletion", [&] { tests.peerStopPreservesSessionStartedByCompletion(); });
    runner.run("peerStartAllowsDestructionDuringStop", [&] { tests.peerStartAllowsDestructionDuringStop(); });
    if (!offline)
        runner.run("socketReopenPreservesNewerEndpoint", [&] { tests.socketReopenPreservesNewerEndpoint(); });
    if (!offline)
        runner.run("socketReopenHonoursAbortDuringDisconnect", [&] { tests.socketReopenHonoursAbortDuringDisconnect(); });
    if (!offline)
        runner.run("socketErrorDoesNotDisconnectReplacement", [&] { tests.socketErrorDoesNotDisconnectReplacement(); });
    if (!offline)
        runner.run("deviceBoundRelayKeepsConcurrentClientSessionsIndependent", [&] { tests.deviceBoundRelayKeepsConcurrentClientSessionsIndependent(); });
    if (!offline)
        runner.run("accountOnlyRelayStillRejectsDuplicateClients", [&] { tests.accountOnlyRelayStillRejectsDuplicateClients(); });
    if (!offline)
        runner.run("relayRejectsAnImpersonatedAccountDevice", [&] { tests.relayRejectsAnImpersonatedAccountDevice(); });
    if (!offline)
        runner.run("managedClientRejectsAnAccountOnlyRelay", [&] { tests.managedClientRejectsAnAccountOnlyRelay(); });
    if (!offline)
        runner.run("managedPeerRecoversWhenAccountVerificationReturns", [&] { tests.managedPeerRecoversWhenAccountVerificationReturns(); });
    if (!offline)
        runner.run("peerIdleDeadlineRetiresAfterRequest", [&] { tests.peerIdleDeadlineRetiresAfterRequest(); });
    if (!offline)
        runner.run("peerMayBeDestroyedByCompletion", [&] { tests.peerMayBeDestroyedByCompletion(); });
    if (!offline)
        runner.run("relayTracksOnlyLiveDeadlinesAndHeartbeats", [&] { tests.relayTracksOnlyLiveDeadlinesAndHeartbeats(); });
    if (!offline)
        runner.run("reopeningCanDestroyTheSocketFromDisconnect", [&] { tests.reopeningCanDestroyTheSocketFromDisconnect(); });
    if (!offline)
        runner.run("hostNameDialUsesReachableAddress", [&] { tests.hostNameDialUsesReachableAddress(); });
    if (!offline)
        runner.run("cancelledQueuedOpenStaysClosed", [&] { tests.cancelledQueuedOpenStaysClosed(); });
    if (!offline)
        runner.run("privatePresentationsDoNotConsumePublicPagination", [&] { tests.privatePresentationsDoNotConsumePublicPagination(); });
    if (!offline)
        runner.run("localFirstAndSameAccountOnly", [&] { tests.localFirstAndSameAccountOnly(); });
    if (!offline)
        runner.run("remoteRelayAndUnreachableLanFallback", [&] { tests.remoteRelayAndUnreachableLanFallback(); });
    if (!offline && selection == "relayHonoursLongerPeerDeadline")
        runner.run("relayHonoursLongerPeerDeadline", [&] { tests.relayHonoursLongerPeerDeadline(); });
    if (!offline && selection == "relayValidatesRequestedDeadline")
        runner.run("relayValidatesRequestedDeadline", [&] { tests.relayValidatesRequestedDeadline(); });
    if (!offline)
        runner.run("rejectsCredentialsAndUnsafeTransport", [&] { tests.rejectsCredentialsAndUnsafeTransport(); });
    if (!offline)
        runner.run("expiredAuthorityAndStoppedHostDisappear", [&] { tests.expiredAuthorityAndStoppedHostDisappear(); });
    if (!offline)
        runner.run("localListenerRejectsUnauthenticatedRequests", [&] { tests.localListenerRejectsUnauthenticatedRequests(); });
    runner.run("filesAreBoundedAndConfined", [&] { tests.filesAreBoundedAndConfined(); });
    if (!offline)
        runner.run("sessionVerifierIsolatesCookiesAndRejectsRedirect", [&] { tests.sessionVerifierIsolatesCookiesAndRejectsRedirect(); });
    if (!offline)
        runner.run("deviceSessionVerifierUsesOnlyTheAuthorityResponse", [&] { tests.deviceSessionVerifierUsesOnlyTheAuthorityResponse(); });
    if (!offline)
        runner.run("tlsLocalPinAndRelayTrust", [&] { tests.tlsLocalPinAndRelayTrust(); });
    return runner.result();
}
