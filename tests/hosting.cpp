#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <iiFileProviderNativeDevice.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <format>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include "SignalRecorder.h"
#include "NetworkFixture.h"
#include "TestPaths.h"
#include <iiFileProviderPresentation.h>
#include <iiWebServer.h>

using namespace iiWebServer;
namespace {
Authenticator accounts() {
    return [](const std::string &token, AuthCompletion done) {
        done({token.starts_with("alice") ? "alice" : token == "bob" ? "bob" : std::string(),
              (nowMillis() + 1000 * std::int64_t(60))});
    };
}
PeerOptions options(std::uint16_t port, const std::string &id, const std::string &token = "alice") {
    PeerOptions o;
    o.relayUrl = std::string(std::format("ws://127.0.0.1:{}",port));
    o.credential = token; o.peerId = id; o.name = id;
    o.listenAddress = Address::loopback();
    o.localAddresses = {"127.0.0.1"};
    o.localTimeoutMs = 150; o.requestTimeoutMs = 2000;
    return o;
}
ii::json::Object reply(Peer &client, const std::string &target, const ii::json::Object &payload, std::string *route = nullptr) {
    web_test::SignalRecorder done(&client, &Peer::completed);
    const auto id = client.request(target, payload);
    auto& events=client.callbacks.events;
    const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while(std::chrono::steady_clock::now()<end) {
        for (const auto &event : done) if (std::get<0>(event) == id) {
            if (route) *route = std::get<2>(event);
            return std::get<1>(event);
        }
        web_test::processFor(events, 5);
    }
    return {{"error", "test_timeout"}};
}
}

class HostingTests final {
    ii::runtime::EventLoop events{8192};
    ii::runtime::CallbackScope callbacks{events};
public:
    // A faulty direct observer cannot suppress the next independent signal.
    // Destruction must never replay a stop into an owner that is unwinding.
    void stopAndTransportFailuresStayLocal() {
        int states = 0, peers = 0, errors = 0, disconnects = 0;
        {
            Peer client(events);
            client.stateChanged.subscribe(callbacks, [&] { if (++states == 1) throw 12; });
            client.peersChanged.subscribe(callbacks, [&] { ++peers; });
            client.stop();
            client.stop();
            CTEST_COMPARE(states, 2);
            CTEST_COMPARE(peers, 2);
        }
        CTEST_COMPARE(states, 2);
        CTEST_COMPARE(peers, 2);
        WebSocket socket(events);
        socket.errorOccurred.subscribe(callbacks, [&] { ++errors; throw 13; });
        socket.disconnected.subscribe(callbacks, [&] { ++disconnects; });
        socket.open(std::string("invalid://first"));
        CTEST_WAIT_DEFAULT(errors == 1 && disconnects == 1);
        socket.open(std::string("invalid://second"));
        CTEST_WAIT_DEFAULT(errors == 2 && disconnects == 2);
    }

    // A policy change made by a direct stop observer cancels the older start.
    // Requiring binding again must still reject an account-only relay.
    // The relay must reject one failed operation, then accept a fresh one.
    // A duplicate completion or a throw after success cannot revoke the result.
    void verifierFailureIsConfinedToItsRequest() {
        int calls = 0;
        RelayServer relay([&](const std::string &, AuthCompletion done) {
            if (++calls == 1) throw 1;
            done({"fixture", (nowMillis() + 1000 * std::int64_t(60))});
            done({});
            throw 2;
        }, events);
        CTEST_CHECK(relay.listen(Address::loopback()));
        Peer failed(events), next(events);
        auto config = options(relay.port(), "fixture-client");
        config.localEnabled = false; config.hostFiles = false;
        CTEST_CHECK(failed.start(config));
        CTEST_WAIT_DEFAULT(!failed.errorString().empty());
        CTEST_CHECK(!failed.isReady());
        failed.stop();
        CTEST_CHECK(next.start(config));
        CTEST_WAIT_DEFAULT(next.isReady());
        CTEST_COMPARE(calls, 2);
    }
    void bindingPolicyChangeSupersedesOlderPeerStart() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer client(events); CTEST_CHECK(client.requireDeviceBinding(true));
        auto config = options(relay.port(), "registered-client"); config.localEnabled = false; config.hostFiles = false;
        bool armed = true, changed = false;
        client.stateChanged.subscribe(callbacks, [&] {
            if (!armed) return;
            armed = false; changed = client.requireDeviceBinding(false);
        });
        CTEST_CHECK(!client.start(config)); CTEST_CHECK(changed);
        web_test::processFor(events, 100); CTEST_CHECK(!client.isReady());
        CTEST_CHECK(client.requireDeviceBinding(true)); CTEST_CHECK(client.start(config));
        CTEST_WAIT_DEFAULT(!client.errorString().empty());
        CTEST_CHECK(!client.isReady()); CTEST_COMPARE(client.errorString(), "device_binding_required");
    }

    // Reasserting the same policy during stop is not a replacement request.
    void unchangedBindingPolicyKeepsPeerStart() {
        DeviceAuthenticator verify = [](const std::string &credential, DeviceAuthCompletion done) {
            const auto device = credential == "fixture" ? std::string("registered-client") : std::string();
            done({{device.empty() ? std::string() : "alice", (nowMillis() + 1000 * std::int64_t(60))}, device});
        };
        RelayServer relay(verify, RelayServer::DeviceBound, events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer client(events); CTEST_CHECK(client.requireDeviceBinding(true));
        auto config = options(relay.port(), "registered-client", "fixture"); config.localEnabled = false; config.hostFiles = false;
        bool armed = true, accepted = false;
        client.stateChanged.subscribe(callbacks, [&] {
            if (!armed) return;
            armed = false; accepted = client.requireDeviceBinding(true);
        });
        CTEST_CHECK(client.start(config)); CTEST_CHECK(accepted);
        CTEST_WAIT_DEFAULT(client.isReady()); CTEST_COMPARE(client.accountId(), std::string("alice"));
    }

    // A newer client selected by a synchronous stop observer must remain the
    // one authenticated by the relay. No real account or network is involved.
    void peerStartPreservesReentrantNewerClient() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host(events), client(events);
        auto hostOptions = options(relay.port(), "host"); hostOptions.localEnabled = false;
        CTEST_CHECK(host.start(hostOptions, [](const auto &peer, const auto &) { return ii::json::Object{{"peer", peer}}; }));
        CTEST_WAIT_DEFAULT(host.isReady());
        auto oldOptions = options(relay.port(), "old-client"); oldOptions.localEnabled = false; oldOptions.hostFiles = false;
        auto newOptions = oldOptions; newOptions.peerId = "new-client"; newOptions.name = "new-client";
        bool armed = true, nestedStarted = false;
        client.stateChanged.subscribe(callbacks, [&] {
            if (!armed) return;
            armed = false; nestedStarted = client.start(newOptions);
        });
        CTEST_CHECK(!client.start(oldOptions)); CTEST_CHECK(nestedStarted);
        CTEST_WAIT_DEFAULT(client.isReady()); CTEST_WAIT_COMPARE(client.peers().size(), 1);
        CTEST_COMPARE(reply(client, "host", {}).field("peer").text(), std::string("new-client"));
    }

    // Pending request completion may itself start the next session. Cleanup of
    // the older session must not clear the replacement's credential or handler.
    void peerStopPreservesSessionStartedByCompletion() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host(events), client(events);
        auto hostOptions = options(relay.port(), "host"); hostOptions.localEnabled = false;
        CTEST_CHECK(host.start(hostOptions, [](const auto &peer, const auto &) { return ii::json::Object{{"peer", peer}}; }));
        auto oldOptions = options(relay.port(), "old-client"); oldOptions.localEnabled = false; oldOptions.hostFiles = false;
        CTEST_CHECK(client.start(oldOptions)); CTEST_WAIT_DEFAULT(host.isReady() && client.isReady());
        auto newOptions = oldOptions; newOptions.peerId = "new-client"; newOptions.name = "new-client";
        bool nestedStarted = false;
        const auto requestId = client.request("host", {});
        client.completed.subscribe(callbacks, [&](const std::string &id, const ii::json::Object &, const std::string &) {
            if (id == requestId) nestedStarted = client.start(newOptions);
        });
        client.stop(); CTEST_CHECK(nestedStarted);
        CTEST_WAIT_DEFAULT(client.isReady()); CTEST_WAIT_COMPARE(client.peers().size(), 1);
        CTEST_COMPARE(reply(client, "host", {}).field("peer").text(), std::string("new-client"));
    }

    // A direct observer may own and destroy the peer during a stop signal.
    void peerStartAllowsDestructionDuringStop() {
        auto *peer = new Peer(events); ii::runtime::Observed<Peer> alive(peer);
        peer->stateChanged.subscribe(callbacks, [&] { if (peer) { auto *old = peer; peer = nullptr; delete old; } });
        const auto config = options(1, "client");
        CTEST_CHECK(!peer->start(config)); CTEST_CHECK(!alive);
    }

    // Reopening while the old connection emits disconnected must keep a newer
    // endpoint selected by that observer rather than install the older URL.
    void socketReopenPreservesNewerEndpoint() {
        WebSocketServer oldServer(events), newServer(events);
        CTEST_CHECK(oldServer.listen(Address::loopback(), 0, {}));
        CTEST_CHECK(newServer.listen(Address::loopback(), 0, {}));
        const std::string oldUrl(std::format("ws://127.0.0.1:{}",oldServer.serverPort()));
        const std::string newUrl(std::format("ws://127.0.0.1:{}",newServer.serverPort()));
        WebSocket socket(events); web_test::SignalRecorder oldConnections(&oldServer, &WebSocketServer::newConnection);
        web_test::SignalRecorder newConnections(&newServer, &WebSocketServer::newConnection);
        socket.open(oldUrl); CTEST_WAIT_DEFAULT(socket.state() == ii::network::SocketState::connected);
        CTEST_WAIT_COMPARE(oldConnections.size(), 1);
        bool armed = true;
        socket.disconnected.subscribe(callbacks, [&] { if (armed) { armed = false; socket.open(newUrl); } });
        socket.open(oldUrl);
        CTEST_WAIT_DEFAULT(!armed && socket.state() == ii::network::SocketState::connected);
        CTEST_WAIT_COMPARE(newConnections.size(), 1); CTEST_COMPARE(oldConnections.size(), 1);
    }

    // A close/abort request during the old disconnect cancels the outer open.
    void socketReopenHonoursAbortDuringDisconnect() {
        WebSocketServer server(events); CTEST_CHECK(server.listen(Address::loopback(), 0, {}));
        const std::string url(std::format("ws://127.0.0.1:{}",server.serverPort()));
        WebSocket socket(events); web_test::SignalRecorder connections(&server, &WebSocketServer::newConnection);
        socket.open(url); CTEST_WAIT_DEFAULT(socket.state() == ii::network::SocketState::connected);
        CTEST_WAIT_COMPARE(connections.size(), 1);
        bool armed = true;
        socket.disconnected.subscribe(callbacks, [&] { if (armed) { armed = false; socket.abort(); } });
        socket.open(url); web_test::processFor(events, 100);
        CTEST_CHECK(!armed); CTEST_COMPARE(socket.state(), ii::network::SocketState::closed);
        CTEST_COMPARE(connections.size(), 1);
    }

    // A failed connection may be replaced in the error observer. Its retired
    // disconnected event must not be delivered as the new socket's event.
    void socketErrorDoesNotDisconnectReplacement() {
        WebSocketServer server(events); CTEST_CHECK(server.listen(Address::loopback(), 0, {}));
        const std::string url(std::format("ws://127.0.0.1:{}",server.serverPort()));
        WebSocket socket(events); bool armed = true; int retiredDisconnects = 0;
        socket.errorOccurred.subscribe(callbacks, [&] { if (armed) { armed = false; socket.open(url); } });
        socket.disconnected.subscribe(callbacks, [&] { if (!armed) ++retiredDisconnects; });
        socket.open(std::string("invalid://fixture"));
        CTEST_WAIT_DEFAULT(!armed && socket.state() == ii::network::SocketState::connected);
        CTEST_COMPARE(retiredDisconnects, 0);
    }

    // A verified device may have independent, non-host application sessions.
    // Their responses remain tied to sockets; host identity stays exclusive.
    void deviceBoundRelayKeepsConcurrentClientSessionsIndependent() {
        DeviceAuthenticator auth = [](const std::string &credential, DeviceAuthCompletion done) {
            const std::string device = credential == "host-token" ? "registered-host"
                : credential == "client-token" ? "registered-client"
                : credential == "other-token" ? "other-device" : std::string();
            done({{device.empty() ? std::string() : "alice", (nowMillis() + 1000 * std::int64_t(60))}, device});
        };
        RelayServer relay(auth, RelayServer::DeviceBound, events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host(events), first(events), second(events);
        CTEST_CHECK(host.requireDeviceBinding(true)); CTEST_CHECK(first.requireDeviceBinding(true));
        CTEST_CHECK(second.requireDeviceBinding(true));
        auto hostOptions = options(relay.port(), "registered-host", "host-token"); hostOptions.localEnabled = false;
        auto clientOptions = options(relay.port(), "registered-client", "client-token");
        clientOptions.localEnabled = false; clientOptions.hostFiles = false;
        CTEST_CHECK(host.start(hostOptions, [](const auto &peer, const auto &payload) {
            return ii::json::Object{{"ok", true}, {"peer", peer}, {"value", payload.field("value")}};
        }));
        CTEST_WAIT_DEFAULT(host.isReady());
        CTEST_CHECK(first.start(clientOptions)); CTEST_WAIT_DEFAULT(first.isReady());
        CTEST_CHECK(second.start(clientOptions));
        CTEST_WAIT_VERIFY(second.isReady() || !second.errorString().empty(), 5000);
        CTEST_CHECK_MESSAGE(second.isReady(), (second.errorString()).c_str());
        CTEST_WAIT_COMPARE(first.peers().size(), 1); CTEST_WAIT_COMPARE(second.peers().size(), 1);

        web_test::SignalRecorder firstReplies(&first, &Peer::completed), secondReplies(&second, &Peer::completed);
        const auto firstId = first.request("registered-host", {{"value", "first"}});
        const auto secondId = second.request("registered-host", {{"value", "second"}});
        CTEST_CHECK(!firstId.empty() && !secondId.empty());
        CTEST_WAIT_DEFAULT(firstReplies.size() == 1 && secondReplies.size() == 1);
        CTEST_COMPARE(std::get<0>(firstReplies[0]), firstId);
        CTEST_COMPARE(std::get<0>(secondReplies[0]), secondId);
        CTEST_COMPARE(std::get<1>(firstReplies[0]).field("value").text(), "first");
        CTEST_COMPARE(std::get<1>(secondReplies[0]).field("value").text(), "second");
        CTEST_COMPARE(std::get<1>(firstReplies[0]).field("peer").text(), "registered-client");
        CTEST_COMPARE(std::get<1>(secondReplies[0]).field("peer").text(), "registered-client");
        first.stop();
        CTEST_CHECK(second.isReady());
        CTEST_COMPARE(reply(second, "registered-host", {{"value", "after-stop"}}).field("value").text(), "after-stop");

        // Neither another verified device nor a host role may reuse this ID.
        Peer wrongDevice(events); auto wrong = clientOptions; wrong.credential = "other-token";
        CTEST_CHECK(wrongDevice.start(wrong)); CTEST_WAIT_DEFAULT(!wrongDevice.errorString().empty());
        CTEST_CHECK(!wrongDevice.isReady());
        Peer promoted(events); auto hostConflict = clientOptions; hostConflict.hostFiles = true;
        CTEST_CHECK(promoted.start(hostConflict)); CTEST_WAIT_DEFAULT(!promoted.errorString().empty());
        CTEST_CHECK(!promoted.isReady());
        Peer duplicateHost(events); auto duplicate = hostOptions;
        CTEST_CHECK(duplicateHost.start(duplicate)); CTEST_WAIT_DEFAULT(!duplicateHost.errorString().empty());
        CTEST_CHECK(!duplicateHost.isReady());
    }

    // Account-only relays retain their existing exclusive peer registration.
    void accountOnlyRelayStillRejectsDuplicateClients() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer first(events), second(events); auto config = options(relay.port(), "same-client");
        config.localEnabled = false; config.hostFiles = false;
        CTEST_CHECK(first.start(config)); CTEST_WAIT_DEFAULT(first.isReady());
        CTEST_CHECK(second.start(config)); CTEST_WAIT_DEFAULT(!second.errorString().empty());
        CTEST_CHECK(!second.isReady()); CTEST_COMPARE(second.errorString(), "duplicate_peer");
    }

    // In device-bound mode a valid account session must not register a
    // different device's id, even if that device belongs to the same account.
    void relayRejectsAnImpersonatedAccountDevice() {
        DeviceAuthenticator auth = [](const std::string &credential, DeviceAuthCompletion done) {
            const std::string device = credential == "host-token" ? "registered-host"
                : credential == "client-token" ? "registered-client" : std::string();
            done({{device.empty() ? std::string() : "alice", (nowMillis() + 1000 * std::int64_t(60))}, device});
        };
        RelayServer relay(auth, RelayServer::DeviceBound, events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer attacker(events); auto bad = options(relay.port(), "registered-host", "client-token"); bad.localEnabled = false;
        CTEST_CHECK(attacker.start(bad)); CTEST_WAIT_DEFAULT(!attacker.errorString().empty());
        CTEST_CHECK(!attacker.isReady()); attacker.stop();
        Peer host(events), client(events);
        CTEST_CHECK(host.requireDeviceBinding(true)); CTEST_CHECK(client.requireDeviceBinding(true));
        auto hostOptions = options(relay.port(), "registered-host", "host-token"); hostOptions.localEnabled = false;
        auto clientOptions = options(relay.port(), "registered-client", "client-token");
        clientOptions.localEnabled = false; clientOptions.hostFiles = false;
        CTEST_CHECK(host.start(hostOptions, [](const auto &, const auto &) { return ii::json::Object{{"ok", true}}; }));
        CTEST_CHECK(client.start(clientOptions));
        CTEST_WAIT_DEFAULT(host.isReady() && client.isReady()); CTEST_WAIT_COMPARE(client.peers().size(), 1);
        CTEST_CHECK(reply(client, "registered-host", {}).field("ok").flag());
    }
    // Account-only relays must not be accepted as the managed, device-bound
    // service even though they authenticate the correct account subject.
    void managedClientRejectsAnAccountOnlyRelay() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer client(events); CTEST_CHECK(client.requireDeviceBinding(true));
        auto config = options(relay.port(), "client"); config.localEnabled = false; config.hostFiles = false;
        CTEST_CHECK(client.start(config)); CTEST_WAIT_DEFAULT(!client.errorString().empty());
        CTEST_CHECK(!client.isReady()); CTEST_COMPARE(client.errorString(), "device_binding_required");
    }
    // Account verification can fail during an outage even when the same
    // device session becomes valid again. No request is authorized while the
    // verifier refuses it; the managed peer must recover without a new URL or
    // another call to start. The fixture owns both peers and the loopback relay.
    void managedPeerRecoversWhenAccountVerificationReturns() {
        bool available = false; int attempts = 0;
        DeviceAuthenticator verify = [&](const std::string &credential, DeviceAuthCompletion done) {
            ++attempts;
            if (!available || credential != "client-token") { done({}); return; }
            done({{"alice", (nowMillis() + 1000 * std::int64_t(60))}, "registered-client"});
        };
        RelayServer relay(verify, RelayServer::DeviceBound, events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer client(events); CTEST_CHECK(client.requireDeviceBinding(true));
        auto config = options(relay.port(), "registered-client", "client-token");
        config.localEnabled = false; config.hostFiles = false;
        CTEST_CHECK(client.start(config));
        CTEST_WAIT_DEFAULT(!client.errorString().empty()); CTEST_CHECK(!client.isReady());
        web_test::processFor(events, 1300); CTEST_CHECK(!client.isReady());
        available = true;
        CTEST_WAIT_VERIFY(client.isReady(), 7000);
        CTEST_CHECK(attempts >= 2); CTEST_COMPARE(client.accountId(), "alice");
        CTEST_CHECK(client.errorString().empty());
    }
    void peerIdleDeadlineRetiresAfterRequest() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer peer(events); auto config = options(relay.port(), "idle-peer"); config.localEnabled = false;
        CTEST_CHECK(peer.start(config)); CTEST_WAIT_DEFAULT(peer.isReady());
        CTEST_CHECK(!peer.nextDeadline().has_value());
        web_test::SignalRecorder completed(&peer, &Peer::completed);
        const auto request = peer.request("missing-host", {}); CTEST_CHECK(!request.empty()); CTEST_CHECK(peer.nextDeadline().has_value());
        CTEST_WAIT_COMPARE(completed.size(), 1); CTEST_CHECK(!peer.nextDeadline().has_value());
    }
    void peerMayBeDestroyedByCompletion() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        auto *peer = new Peer(events); ii::runtime::Observed<Peer> alive(peer);
        auto config = options(relay.port(), "retiring-peer"); config.localEnabled = false;
        CTEST_CHECK(peer->start(config)); CTEST_WAIT_DEFAULT(peer->isReady());
        peer->completed.subscribe(callbacks, [peer] { delete peer; });
        CTEST_CHECK(!peer->request("missing-host", {}).empty());
        CTEST_WAIT_DEFAULT(!alive);
    }
    void relayTracksOnlyLiveDeadlinesAndHeartbeats() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        CTEST_CHECK(!relay.nextDeadline().has_value());
        CTEST_CHECK(!relay.heartbeatScheduled());
        Peer peer(events); auto config = options(relay.port(), "heartbeat-peer"); config.localEnabled = false;
        CTEST_CHECK(peer.start(config)); CTEST_WAIT_DEFAULT(peer.isReady());
        CTEST_CHECK(relay.nextDeadline().has_value()); CTEST_CHECK(relay.heartbeatScheduled());
        peer.stop(); CTEST_WAIT_DEFAULT(!relay.nextDeadline().has_value() && !relay.heartbeatScheduled());
        Peer another(events); config.peerId = "stopping-peer";
        CTEST_CHECK(another.start(config)); CTEST_WAIT_DEFAULT(another.isReady());
        CTEST_CHECK(relay.heartbeatScheduled()); relay.stop();
        CTEST_CHECK(!relay.nextDeadline().has_value() && !relay.heartbeatScheduled());
    }
    void reopeningCanDestroyTheSocketFromDisconnect() {
        WebSocketServer server(events); CTEST_CHECK(server.listen(Address::loopback(), 0, {}));
        auto *socket = new WebSocket(events); ii::runtime::Observed<WebSocket> alive(socket);
        const std::string endpoint(std::format("ws://127.0.0.1:{}",server.serverPort()));
        socket->open(endpoint);
        CTEST_WAIT_DEFAULT(socket->state() == ii::network::SocketState::connected);
        socket->disconnected.subscribe(callbacks, [socket] { delete socket; });
        socket->open(endpoint);
        CTEST_CHECK(!alive);
    }
    void hostNameDialUsesReachableAddress() {
        WebSocketServer server(events); CTEST_CHECK(server.listen(Address::loopback(), 0, {}));
        WebSocket socket(events); web_test::SignalRecorder connected(&socket, &WebSocket::connected);
        socket.open(std::string(std::format("ws://localhost:{}",server.serverPort())));
        CTEST_WAIT_COMPARE_TIMEOUT(connected.size(), 1, 5000);
    }
    void cancelledQueuedOpenStaysClosed() {
        WebSocketServer server(events); CTEST_CHECK(server.listen(Address::loopback(), 0, {}));
        WebSocket socket(events); web_test::SignalRecorder accepted(&server, &WebSocketServer::newConnection);
        web_test::SignalRecorder connected(&socket, &WebSocket::connected);
        socket.open(std::string(std::format("ws://127.0.0.1:{}",server.serverPort())));
        socket.abort(); web_test::processFor(events, 100);
        CTEST_COMPARE(socket.state(), ii::network::SocketState::closed);
        CTEST_COMPARE(connected.size(), 0); CTEST_COMPARE(accepted.size(), 0);
    }
    void privatePresentationsDoNotConsumePublicPagination() {
        // The fixture runner already reserves a private visible directory.
        // Automatic previews intentionally ignore hidden temporary ancestors.
        const auto root=fio::path(testDirectory())/"public-share";
        testFiles::File::createDirectories(root);
        for (int i = 0; i < 270; ++i) {
            testFiles::Device output(false);
            output.open(root/std::format(".asset-{}.iisacc-preview",i),{.write=true, .exclusive=true, .noFollow=true});
            constexpr std::string_view bytes="private derived fixture";
            CTEST_COMPARE(output.write(bytes.data(), bytes.size()), bytes.size());
        }
        for (const auto &name : {"public.txt", ".public-hidden"}) {
            testFiles::File::create(root/name,"original");
        }
        FileShare share(fio::text(root));
        const auto listed = share.handle({{"op", "list"}, {"path", ""}});
        CTEST_CHECK(listed.field("ok").flag()); CTEST_COMPARE(listed.field("entries").array().size(), 2);
        CTEST_CHECK(listed.field("nextCursor").text().empty());
        CTEST_CHECK(!share.handle({{"op", "stat"}, {"path", ".asset-0.iisacc-preview"}}).field("ok").flag());
        CTEST_CHECK(!share.handle({{"op", "write"}, {"path", "public.txt.iisacc.json"}, {"data", ""}}).field("ok").flag());
        CTEST_CHECK(share.handle({{"op", "stat"}, {"path", "public.txt"}}).field("ok").flag());
        CTEST_CHECK(share.handle({{"op", "write"}, {"path", "uploaded.txt"}, {"data", "cHVibGlzaGVk"}}).field("ok").flag());
        CTEST_CHECK(iiFileProvider::native::Presentation::waitForIdle(std::chrono::seconds(15)));
        const auto uploaded = iiFileProvider::native::Presentation::load(root/"uploaded.txt");
        CTEST_CHECK(uploaded); CTEST_COMPARE(uploaded->details.size, std::uint64_t(9));
    }
    void localFirstAndSameAccountOnly() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host(events), client(events), stranger(events);
        CTEST_CHECK(host.start(options(relay.port(), "host"), [](const auto &sender, const auto &p) {
            return ii::json::Object{{"ok", true}, {"sender", sender}, {"echo", p}};
        }));
        CTEST_CHECK(client.start(options(relay.port(), "client")));
        CTEST_CHECK(stranger.start(options(relay.port(), "stranger", "bob")));
        CTEST_WAIT_DEFAULT(host.isReady() && client.isReady() && stranger.isReady());
        CTEST_WAIT_COMPARE(client.peers().size(), 1);
        CTEST_COMPARE(stranger.peers().size(), 0);
        std::string route;
        auto result = reply(client, "host", {{"value", "nearby"}}, &route);
        CTEST_COMPARE(result.field("sender").text(), "client");
        CTEST_COMPARE(result.field("echo").object().field("value").text(), "nearby");
        CTEST_COMPARE(route, "local");
        CTEST_CHECK(!reply(stranger, "host", {}).field("ok").flag());
    }
    void remoteRelayAndUnreachableLanFallback() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        for (bool local : {false, true}) {
            Peer host(events), client(events);
            auto o = options(relay.port(), "host"); o.localEnabled = local;
            // A deliberately unavailable loopback address makes the local path fail.
            o.localAddresses = {"127.0.0.2"};
            CTEST_CHECK(host.start(o, [](const auto &, const auto &) { return ii::json::Object{{"ok", true}, {"data", "remote"}}; }));
            CTEST_CHECK(client.start(options(relay.port(), "client")));
            CTEST_WAIT_DEFAULT(host.isReady() && client.isReady());
            CTEST_WAIT_COMPARE(client.peers().size(), 1);
            std::string route;
            CTEST_COMPARE(reply(client, "host", {}, &route).field("data").text(), "remote");
            CTEST_COMPARE(route, "remote");
        }
    }
    // An internet transfer may take longer than the legacy relay's fixed
    // fifteen-second route lifetime. The peer's explicit deadline must remain
    // authoritative while the server bounds its own retained route.
    void relayHonoursLongerPeerDeadline() {
        // Let the relay service its own timers while the host is busy.
        ii::runtime::EventLoop relayEvents(8192);
        RelayServer relay(accounts(), relayEvents); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host(events), client(events);
        auto hostOptions = options(relay.port(), "slow-host"); hostOptions.localEnabled = false;
        auto clientOptions = options(relay.port(), "slow-client");
        clientOptions.localEnabled = false; clientOptions.hostFiles = false; clientOptions.requestTimeoutMs = 22000;
        int calls = 0;
        CTEST_CHECK(host.start(hostOptions, [&](const auto &, const auto &) {
            ++calls; web_test::processFor(relayEvents, 16500);
            return ii::json::Object{{"ok", true}, {"value", "delayed"}};
        }));
        CTEST_CHECK(client.start(clientOptions));
        CTEST_WAIT_DEFAULT((relayEvents.poll(), host.isReady() && client.isReady())); CTEST_WAIT_DEFAULT((relayEvents.poll(),client.peers().size()==1));
        web_test::SignalRecorder completed(&client, &Peer::completed);
        const auto id = client.request("slow-host", {});
        CTEST_WAIT_VERIFY((relayEvents.poll(), !completed.empty()), 26000);
        CTEST_COMPARE(completed.size(), 1); CTEST_COMPARE(std::get<0>(completed[0]), id);
        CTEST_CHECK(std::get<1>(completed[0]).field("ok").flag());
        CTEST_COMPARE(std::get<1>(completed[0]).field("value").text(), std::string("delayed"));
        CTEST_COMPARE(std::get<2>(completed[0]), std::string("remote")); CTEST_COMPARE(calls, 1);
    }
    // Older senders omit the new lifetime; malformed or unbounded values must
    // be rejected before a request is delivered to the host.
    void relayValidatesRequestedDeadline() {
        // Let the relay service its own timers while the host is busy.
        ii::runtime::EventLoop relayEvents(8192);
        RelayServer relay(accounts(), relayEvents); CTEST_CHECK(relay.listen(Address::loopback()));
        
        Peer host(events); auto hostOptions = options(relay.port(), "timeout-host"); hostOptions.localEnabled = false;
        int calls = 0; int observed = -1;
        CTEST_CHECK(host.start(hostOptions, [&](const auto &, const auto &) {
            ++calls; web_test::processFor(relayEvents, 50); observed = relay.nextDeadline().value_or(std::chrono::milliseconds(-1)).count();
            return ii::json::Object{{"ok", true}};
        }));
        CTEST_WAIT_DEFAULT((relayEvents.poll(),host.isReady()));
        int sequence = 0;
        const auto attempt = [&](const ii::json::Item &lifetime, bool present, bool accepted) {
            WebSocket client(events); bool connected = false, registered = false, responseSeen = false;
            ii::json::Object response;
            const auto send = [&](const ii::json::Object &message) {
                client.sendTextMessage(std::string(ii::json::serialize(message)));
            };
            client.connected.subscribe(client.callbacks, [&] {
                connected = true; send({{"type", "auth"}, {"credential", "alice"}});
            });
            client.textMessageReceived.subscribe(client.callbacks, [&](const std::string &text) {
                const auto message = ii::json::read_document(text).value_or(ii::json::Item{}).object();
                if (message.field("type") == "authenticated")
                    send({{"type", "register"}, {"peerId", std::format("raw-{}",++sequence)},
                          {"service", "files"}, {"host", false}});
                else if (message.field("type") == "registered" && !registered) {
                    registered = true;
                    ii::json::Object request{{"type", "request"}, {"id", "case"}, {"peerId", "timeout-host"}, {"payload", ii::json::Object{}}};
                    if (present) request.set("timeoutMs", lifetime);
                    send(request);
                } else if (message.field("type") == "response") {
                    response = message.field("result").object(); responseSeen = true;
                }
            });
            client.open(std::string(std::format("ws://127.0.0.1:{}",relay.port())));
            CTEST_WAIT_VERIFY((relayEvents.poll(),responseSeen || (connected && registered && client.state() == ii::network::SocketState::closed)), 5000);
            if (accepted) CTEST_CHECK(responseSeen && response.field("ok").flag());
            else CTEST_CHECK(!responseSeen && client.state() == ii::network::SocketState::closed);
        };
        attempt({}, false, true); CTEST_CHECK(observed > 12000 && observed <= 15000);
        attempt(2000, true, true); CTEST_CHECK(observed > 1000 && observed <= 2000);
        for (const ii::json::Item &value : {ii::json::Item(0), ii::json::Item(-1), ii::json::Item(120001), ii::json::Item(1.5),
                                       ii::json::Item("2000"), ii::json::Item(nullptr), ii::json::Item(true)})
            attempt(value, true, false);
        CTEST_COMPARE(calls, 2);
    }
    void rejectsCredentialsAndUnsafeTransport() {
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer p(events);
        auto o = options(relay.port(), "invalid", "invalid");
        CTEST_CHECK(p.start(o));
        CTEST_WAIT_DEFAULT(!p.errorString().empty());
        CTEST_CHECK(!p.isReady());
        o.relayUrl = std::string("ws://192.168.1.1:5000");
        CTEST_CHECK(!p.start(o));
        RelayServer unsafe(accounts(), events);
        CTEST_CHECK(!unsafe.listen(Address::any()));
        o = options(relay.port(), "unsafe"); o.listenAddress = Address::any();
        CTEST_CHECK(!p.start(o));
    }
    void expiredAuthorityAndStoppedHostDisappear() {
        bool valid = true;
        RelayServer relay([&](const auto &, AuthCompletion done) {
            done({valid ? "alice" : std::string(), (nowMillis() + std::int64_t(800))});
        }, events);
        CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host(events), client(events);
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
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host(events); int calls = 0;
        CTEST_CHECK(host.start(options(relay.port(), "host"), [&](const auto &, const auto &) { ++calls; return ii::json::Object{{"ok", true}}; }));
        CTEST_WAIT_DEFAULT(host.isReady());
        WebSocket attack(events);
        attack.connected.subscribe(attack.callbacks, [&] {
            attack.sendTextMessage(R"({"type":"request","id":"attack","payload":{"op":"read","path":"secret"}})");
        });
        attack.open(std::string(std::format("ws://127.0.0.1:{}",host.localPort())));
        web_test::processFor(events, 200);
        CTEST_COMPARE(calls, 0);
        CTEST_CHECK(attack.state() == ii::network::SocketState::closed || attack.state() == ii::network::SocketState::failed);
    }
    void filesAreBoundedAndConfined() {
        testFiles::TemporaryDirectory root(fio::path(testDirectory())), outside(fio::path(testDirectory()));
        CTEST_CHECK(root.isValid() && outside.isValid());
        FileShare share(fio::text(root.path()));
        const std::string data(700000, 'x');
        const auto file=root.path()/"large.bin"; testFiles::File::create(file,data);
        CTEST_COMPARE(std::filesystem::file_size(file),data.size());
        std::string received;
        while (received.size() < data.size()) {
            auto result = share.handle({{"op", "read"}, {"path", "large.bin"}, {"offset", std::to_string(received.size())}});
            CTEST_CHECK(result.field("ok").flag());
            auto chunk = ii::core::decode_base64(result.field("data").text()).value_or("");
            CTEST_CHECK(chunk.size() <= FileShare::ChunkBytes); CTEST_CHECK(!chunk.empty()); received += chunk;
        }
        CTEST_COMPARE(received, data);
        const auto oldVersion = share.handle({{"op", "stat"}, {"path", "large.bin"}}).field("version");
        testFiles::File::write(file, data + "changed");
        CTEST_COMPARE(share.handle({{"op", "read"}, {"path", "large.bin"}, {"version", oldVersion}}).field("error").text(), "file_changed");
        for (const std::string &path : {"../secret", "/etc/passwd", "./large.bin", "a//b", "a\\b", "a:b"})
            CTEST_CHECK(!share.handle({{"op", "read"}, {"path", path}}).field("ok").flag());
        CTEST_CHECK(createLink(fio::text(outside.path()), fio::text(root.path()/fio::path("link"))));
        CTEST_CHECK(!share.handle({{"op", "list"}, {"path", "link"}}).field("ok").flag());
        CTEST_CHECK(share.handle({{"op", "write"}, {"path", "new.txt"}, {"data", "aGVsbG8="}}).field("ok").flag());
        CTEST_CHECK(!share.handle({{"op", "write"}, {"path", "new.txt"}, {"data", "Y2hhbmdlZA=="}}).field("ok").flag());
        CTEST_COMPARE(share.handle({{"op", "read"}, {"path", "new.txt"}}).field("data").text(), "aGVsbG8=");
        CTEST_CHECK(share.handle({{"op", "mkdir"}, {"path", "자료"}}).field("ok").flag());
        CTEST_CHECK(share.handle({{"op", "write"}, {"path", "자료/내용.txt"}, {"data", "aGVsbG8="}}).field("ok").flag());
        CTEST_COMPARE(share.handle({{"op", "read"}, {"path", "자료/내용.txt"}}).field("data").text(), "aGVsbG8=");
        const auto listed = share.handle({{"op", "list"}, {"path", "자료"}});
        CTEST_CHECK(listed.field("ok").flag()); CTEST_COMPARE(listed.field("entries").array().size(), 1);
        const auto lease = root.path()/".iisacc-temporary.lock"; testFiles::File::write(lease,"");
        const auto nestedLease = root.path()/fio::path("자료/.iisacc-temporary.lock"); testFiles::File::write(nestedLease,"");
        for (const auto &entry : share.handle({{"op", "list"}}).field("entries").array())
            CTEST_CHECK(entry.object().field("name") != ".iisacc-temporary.lock");
        CTEST_COMPARE(share.handle({{"op", "list"}, {"path", "자료"}}).field("entries").array().size(), 1);
        for (const auto &reserved : {".iisacc-temporary.lock", "자료/.iisacc-temporary.lock"})
            for (const auto &operation : {"read", "stat", "write", "mkdir", "remove"})
                CTEST_CHECK(!share.handle({{"op", operation}, {"path", reserved}, {"data", "aGVsbG8="}}).field("ok").flag());
        CTEST_CHECK(std::filesystem::exists(lease) && std::filesystem::file_size(lease)==0);
        CTEST_CHECK(std::filesystem::exists(nestedLease) && std::filesystem::file_size(nestedLease)==0);
        bool available = false;
        FileShare guarded(fio::text(root.path()), [&] { return available; });
        CTEST_CHECK(!guarded.handle({{"op", "list"}}).field("ok").flag());
        CTEST_CHECK(!share.handle({{"op", "read"}, {"path", "large.bin"}, {"offset", "-1"}}).field("ok").flag());
    }
    void sessionVerifierIsolatesCookiesAndRejectsRedirect() {
        TestTcpServer http(events); CTEST_CHECK(http.listen(Address::loopback()));
        std::vector<std::string> seen;
        http.newConnection.subscribe(http.callbacks, [&] {
            auto *s = http.nextPendingConnection();
            s->readyRead.subscribe(s->callbacks, [&, s] {
                const auto bytes = s->readAll(); if (!bytes.contains("\r\n\r\n")) return;
                seen.push_back(bytes);
                if (ii::core::ascii_lower(bytes).contains("cookie: redirect")) {
                    s->write("HTTP/1.1 302 Found\r\nLocation: /elsewhere\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    s->disconnectFromHost(); return;
                }
                const bool alice = ii::core::ascii_lower(bytes).contains("cookie: alice");
                std::string body = alice ? R"({"data":{"accountSession":{"account":{"sub":"verified-alice"}}}})" : R"({"data":{"accountSession":{"account":null}}})";
                if (ii::core::ascii_lower(bytes).contains("cookie: partial")) body = R"({"data":{"accountSession":{"account":{"sub":"forged"}}},"errors":[{"message":"Failed"}]})";
                s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nSet-Cookie: injected=secret\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
                s->disconnectFromHost();
            });

        });
        SessionAuthenticator auth(std::string(std::format("http://127.0.0.1:{}/Account/GraphQL",http.serverPort())), events);
        std::vector<Principal> verified;
        auth.authenticate("alice", [&](Principal p) { verified.push_back(p); });
        CTEST_WAIT_COMPARE(verified.size(), 1);
        CTEST_COMPARE(verified[0].accountId, "verified-alice");
        CTEST_CHECK(seen[0].starts_with("POST /Account/GraphQL "));
        const auto input = ii::json::read_document(seen[0].substr(seen[0].find("\r\n\r\n") + 4)).value_or(ii::json::Item{}).object();
        CTEST_COMPARE(input.field("query").text(), std::string("query AccountSession { accountSession { account { sub } } }"));
        auth.authenticate("bob", [&](Principal p) { verified.push_back(p); });
        CTEST_WAIT_COMPARE(verified.size(), 2);
        CTEST_CHECK(verified[1].accountId.empty());
        CTEST_CHECK(!seen[1].contains("injected"));
        auth.authenticate("redirect", [&](Principal p) { verified.push_back(p); });
        CTEST_WAIT_COMPARE(verified.size(), 3);
        CTEST_CHECK(verified[2].accountId.empty());
        CTEST_COMPARE(seen.size(), 3);
        auth.authenticate("partial", [&](Principal p) { verified.push_back(p); });
        CTEST_WAIT_COMPARE(verified.size(), 4);
        CTEST_CHECK(verified[3].accountId.empty());
    }
    void deviceSessionVerifierUsesOnlyTheAuthorityResponse() {
        TestTcpServer http(events); CTEST_CHECK(http.listen(Address::loopback()));
        std::vector<std::string> seen;
        http.newConnection.subscribe(http.callbacks, [&] {
            auto *socket = http.nextPendingConnection();
            socket->readyRead.subscribe(socket->callbacks, [&, socket] {
                const auto bytes = socket->readAll(); if (!bytes.contains("\r\n\r\n")) return;
                seen.push_back(bytes);
                const std::string body = ii::core::ascii_lower(bytes).contains("cookie: valid")
                    ? R"({"data":{"appSession":{"account":{"sub":"verified"},"device":{"id":"registered-device"}}}})"
                    : R"({"data":{"appSession":{"account":{"sub":"verified"},"device":null}}})";
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: "
                    + std::to_string(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });

        });
        SessionAuthenticator auth(std::string(std::format("http://127.0.0.1:{}/Account/GraphQL",http.serverPort())), events);
        std::vector<DevicePrincipal> verified;
        auth.authenticateDevice("valid", [&](DevicePrincipal p) { verified.push_back(p); });
        CTEST_WAIT_COMPARE(verified.size(), 1);
        CTEST_COMPARE(verified[0].account.accountId, "verified"); CTEST_COMPARE(verified[0].deviceId, "registered-device");
        const auto query = ii::json::read_document(seen[0].substr(seen[0].find("\r\n\r\n") + 4)).value_or(ii::json::Item{}).object().field("query").text();
        CTEST_CHECK(query.contains("appSession(input: {intent: relay})"));
        auth.authenticateDevice("invalid", [&](DevicePrincipal p) { verified.push_back(p); });
        CTEST_WAIT_COMPARE(verified.size(), 2);
        CTEST_CHECK(verified[1].account.accountId.empty()); CTEST_CHECK(verified[1].deviceId.empty());
    }
    void tlsLocalPinAndRelayTrust() {
        TlsConfiguration tls;
        tls.policy.identity.certificate_chain_file = (testDirectory() + "/test-cert.pem");
        tls.policy.identity.private_key_file = (testDirectory() + "/test-key.pem");
        RelayServer relay(accounts(), events); CTEST_CHECK(relay.listen(Address::loopback(), 0, tls));
        auto o = options(relay.port(), "host"); o.relayUrl.replace(0,2,"wss");
        Peer untrusted(events);
        CTEST_CHECK(untrusted.start(o));
        CTEST_WAIT_DEFAULT(!untrusted.errorString().empty()); CTEST_CHECK(!untrusted.isReady()); untrusted.stop();
        o.relayTls.policy.ca_file = (testDirectory() + "/test-ca.pem"); o.localTls = tls;
        Peer host(events), client(events);
        CTEST_CHECK(host.start(o, [](const auto &, const auto &) { return ii::json::Object{{"ok", true}, {"tls", true}}; }));
        o.peerId = "client"; o.hostFiles = false;
        CTEST_CHECK(client.start(o));
        CTEST_WAIT_MESSAGE_DEFAULT(host.isReady() && client.isReady(), (host.errorString() + " / " + client.errorString()).c_str());
        CTEST_WAIT_COMPARE(client.peers().size(), 1);
        std::string route;
        CTEST_CHECK(reply(client, "host", {}, &route).field("tls").flag());
        CTEST_COMPARE(route, "local");
    }
};
int main(int argc, char** argv)
{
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
