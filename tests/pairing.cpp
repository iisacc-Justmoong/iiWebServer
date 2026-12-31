#include <iiJson/Document.h>
#include <string>
#include <string_view>
#include <cstdint>
#include <format>
#include <iiSDKCore/Runtime/Callbacks.h>
#include <iiWebServer.h>
#include "SignalRecorder.h"

using namespace iiWebServer;
using PairingEvents = web_test::SignalRecorder<decltype(&Peer::pairingEvent)>;
namespace {
PeerOptions options(std::uint16_t port, std::string id, std::string account = "alice", bool host = false) {
    PeerOptions o; o.relayUrl = std::string(std::format("ws://127.0.0.1:{}",port));
    o.peerId = id; o.name = id; o.credential = account; o.hostFiles = host;
    o.localEnabled = false; o.requestTimeoutMs = 1000; return o;
}
ii::json::Object pairEvent(PairingEvents &spy, const std::string &id, const std::string &status) {
    for (const auto &entry : spy) {
        const auto value = std::get<0>(entry);
        if (value.field("id").text() == id && value.field("status").text() == status) return value;
    }
    return {};
}
}
class PairingTests final {
    ii::runtime::EventLoop events{8192};
    ii::runtime::CallbackScope callbacks{events};
public:
    void qrRoundTripAndStrictParsing() {
        PairingLink link{std::string("wss://iisacc.com/society/relay"), "desktop-1", std::string(64, 'a')}, decoded;
        CTEST_CHECK(PairingLink::decode(link.encode(), &decoded));
        CTEST_COMPARE(decoded.relayUrl, link.relayUrl); CTEST_COMPARE(decoded.hostId, link.hostId); CTEST_COMPARE(decoded.code, link.code);
        const auto plainRelay = link.relayUrl;
        link.relayUrl = std::string("wss://iisacc.com/relay%2Fsegment/%25encoded");
        CTEST_CHECK(PairingLink::decode(link.encode(), &decoded));
        CTEST_COMPARE(decoded.relayUrl, link.relayUrl);
        link.relayUrl = plainRelay;
        CTEST_CHECK(!PairingLink::decode(link.encode() + "&code=" + std::string(64, 'b'), &decoded));
        CTEST_CHECK(!PairingLink::decode(link.encode() + "#extra", &decoded));
        CTEST_CHECK(!PairingLink::decode("https://example.com", &decoded));
        CTEST_CHECK(!PairingLink::decode(std::string(3000, 'a'), &decoded));
        link.relayUrl = std::string("ws://192.168.1.20:9443"); CTEST_CHECK(link.encode().empty());
        link.relayUrl = std::string("wss://user:secret@iisacc.com"); CTEST_CHECK(link.encode().empty());
        link.relayUrl = std::string("wss://iisacc.com?token=secret"); CTEST_CHECK(link.encode().empty());
        link.relayUrl = std::string("ws://127.0.0.1:1234"); CTEST_CHECK(!link.encode().empty());
    }
    void oneUsePairingNeedsClientConfirmation() {
        RelayServer relay([](const auto &account, AuthCompletion done) { done({std::string(account), (nowMillis() + 1000 * std::int64_t(60))}); }, events);
        CTEST_CHECK(relay.listen(Address::loopback()));
        Peer host(events), client(events), other(events), stranger(events);
        CTEST_CHECK(host.start(options(relay.port(), "Desktop", "alice", true), [](const auto &, const auto &) { return ii::json::Object{{"ok", true}}; }));
        CTEST_CHECK(client.start(options(relay.port(), "iPhone")));
        CTEST_CHECK(other.start(options(relay.port(), "other")));
        CTEST_CHECK(stranger.start(options(relay.port(), "stranger", "bob")));
        CTEST_WAIT_DEFAULT(host.isReady() && client.isReady() && other.isReady() && stranger.isReady());
        PairingEvents hostEvents(&host, &Peer::pairingEvent), clientEvents(&client, &Peer::pairingEvent),
            otherEvents(&other, &Peer::pairingEvent), strangerEvents(&stranger, &Peer::pairingEvent);
        const auto offer = host.createPairingOffer();
        CTEST_WAIT_DEFAULT(!pairEvent(hostEvents, offer, "offered").empty());
        const auto code = pairEvent(hostEvents, offer, "offered").field("code").text();
        CTEST_COMPARE(code.size(), 64);
        const auto wrongAccount = stranger.claimPairingOffer(code, "Desktop");
        CTEST_WAIT_DEFAULT(!pairEvent(strangerEvents, wrongAccount, "error").empty());
        const auto wrongHost = other.claimPairingOffer(code, "different-host");
        CTEST_WAIT_DEFAULT(!pairEvent(otherEvents, wrongHost, "error").empty());
        const auto claim = client.claimPairingOffer(code, "Desktop");
        CTEST_WAIT_DEFAULT(!pairEvent(clientEvents, claim, "claimed").empty());
        CTEST_WAIT_DEFAULT(!pairEvent(hostEvents, offer, "claimed").empty());
        CTEST_CHECK(pairEvent(clientEvents, claim, "paired").empty());
        const auto pairId = pairEvent(clientEvents, claim, "claimed").field("pairingId").text();
        const auto replay = other.claimPairingOffer(code, "Desktop");
        CTEST_WAIT_DEFAULT(!pairEvent(otherEvents, replay, "error").empty());
        other.confirmPairing(pairId);
        web_test::processFor(events, 30); CTEST_CHECK(pairEvent(hostEvents, offer, "paired").empty());
        client.confirmPairing(pairId);
        CTEST_WAIT_DEFAULT(!pairEvent(clientEvents, claim, "paired").empty());
        CTEST_WAIT_DEFAULT(!pairEvent(hostEvents, offer, "paired").empty());
        CTEST_COMPARE(pairEvent(hostEvents, offer, "paired").field("peerId").text(), std::string("iPhone"));
    }
    void cancellationRotationAndHostDisconnectInvalidateOffers() {
        RelayServer relay([](const auto &, AuthCompletion done) { done({"alice", (nowMillis() + 1000 * std::int64_t(60))}); }, events);
        CTEST_CHECK(relay.listen(Address::loopback())); Peer host(events), client(events);
        CTEST_CHECK(host.start(options(relay.port(), "host", "alice", true)));
        CTEST_CHECK(client.start(options(relay.port(), "client")));
        CTEST_WAIT_DEFAULT(host.isReady() && client.isReady());
        PairingEvents h(&host, &Peer::pairingEvent), c(&client, &Peer::pairingEvent);
        auto first = host.createPairingOffer(); CTEST_WAIT_DEFAULT(!pairEvent(h, first, "offered").empty());
        auto code = pairEvent(h, first, "offered").field("code").text();
        auto second = host.createPairingOffer(); CTEST_WAIT_DEFAULT(!pairEvent(h, second, "offered").empty());
        auto rejected = client.claimPairingOffer(code, "host"); CTEST_WAIT_DEFAULT(!pairEvent(c, rejected, "error").empty());
        code = pairEvent(h, second, "offered").field("code").text();
        host.cancelPairing(second); CTEST_WAIT_DEFAULT(!pairEvent(h, second, "cancelled").empty());
        rejected = client.claimPairingOffer(code, "host"); CTEST_WAIT_DEFAULT(!pairEvent(c, rejected, "error").empty());
        auto third = host.createPairingOffer(); CTEST_WAIT_DEFAULT(!pairEvent(h, third, "offered").empty());
        code = pairEvent(h, third, "offered").field("code").text();
        auto claim = client.claimPairingOffer(code, "host"); CTEST_WAIT_DEFAULT(!pairEvent(c, claim, "claimed").empty());
        host.stop(); CTEST_WAIT_DEFAULT(!pairEvent(c, claim, "cancelled").empty());
        CTEST_CHECK(pairEvent(c, claim, "paired").empty());
    }
    void clientsCannotOfferAndAttemptsAreLimited() {
        RelayServer relay([](const auto &, AuthCompletion done) { done({"alice", (nowMillis() + 1000 * std::int64_t(60))}); }, events);
        CTEST_CHECK(relay.listen(Address::loopback())); Peer client(events);
        CTEST_CHECK(client.start(options(relay.port(), "client"))); CTEST_WAIT_DEFAULT(client.isReady());
        PairingEvents captured(&client, &Peer::pairingEvent);
        const auto offer = client.createPairingOffer(); CTEST_WAIT_DEFAULT(!pairEvent(captured, offer, "error").empty());
        std::string claim;
        for (int i = 0; i < 7; ++i) claim = client.claimPairingOffer(std::string(64, 'a'), "host");
        CTEST_WAIT_DEFAULT(!pairEvent(captured, claim, "error").empty());
        CTEST_COMPARE(pairEvent(captured, claim, "error").field("error").text(), std::string("pairing_rate_limited"));
    }
    void expiredAuthenticationCannotCompletePairing() {
        RelayServer relay([](const auto &, AuthCompletion done) { done({"alice", (nowMillis() + std::int64_t(800))}); }, events);
        CTEST_CHECK(relay.listen(Address::loopback())); Peer host(events), client(events);
        CTEST_CHECK(host.start(options(relay.port(), "host", "alice", true)));
        CTEST_CHECK(client.start(options(relay.port(), "client")));
        CTEST_WAIT_DEFAULT(host.isReady() && client.isReady());
        PairingEvents h(&host, &Peer::pairingEvent), c(&client, &Peer::pairingEvent);
        auto offer = host.createPairingOffer(); CTEST_WAIT_DEFAULT(!pairEvent(h, offer, "offered").empty());
        auto claim = client.claimPairingOffer(pairEvent(h, offer, "offered").field("code").text(), "host");
        CTEST_WAIT_DEFAULT(!pairEvent(c, claim, "claimed").empty());
        web_test::processFor(events, 850);
        client.confirmPairing(pairEvent(c, claim, "claimed").field("pairingId").text());
        web_test::processFor(events, 80); CTEST_CHECK(pairEvent(c, claim, "paired").empty());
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
    PairingTests tests;
    runner.run("qrRoundTripAndStrictParsing", [&] { tests.qrRoundTripAndStrictParsing(); });
    if (!offline)
        runner.run("oneUsePairingNeedsClientConfirmation", [&] { tests.oneUsePairingNeedsClientConfirmation(); });
    if (!offline)
        runner.run("cancellationRotationAndHostDisconnectInvalidateOffers", [&] { tests.cancellationRotationAndHostDisconnectInvalidateOffers(); });
    if (!offline)
        runner.run("clientsCannotOfferAndAttemptsAreLimited", [&] { tests.clientsCannotOfferAndAttemptsAreLimited(); });
    if (!offline)
        runner.run("expiredAuthenticationCannotCompletePairing", [&] { tests.expiredAuthenticationCannotCompletePairing(); });
    return runner.result();
}
