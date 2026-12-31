#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include "SignalRecorder.h"
#include "TestPaths.h"
#include <NetworkTransport.h>
#include <iiWebServer.h>
#include "../src/Protocol/BinaryFrame.h"

using namespace iiWebServer;
#include <openssl/hmac.h>
namespace {
std::string fixtureMac(const std::string& data,const std::string& key){
    std::string result(32,0);
    auto* bytes=HMAC(EVP_sha256(),key.data(),int(key.size()),
        reinterpret_cast<const unsigned char*>(data.data()),data.size(),
        reinterpret_cast<unsigned char*>(result.data()),nullptr);
    if(!bytes)throw std::runtime_error("Test authentication failed");
    return ii::core::encode_hex(result);
}
TlsConfiguration trustCertificate(const std::string &fingerprint) {
    TlsConfiguration result; const auto bytes = ii::core::decode_hex(fingerprint).value_or("");
    if (bytes.size() == 32) {
        std::array<unsigned char, 32> pin{}; std::copy(bytes.begin(), bytes.end(), pin.begin());
        result.policy.trusted_certificate_sha256 = pin;
    }
    return result;
}
}
class LanTests final {
    ii::runtime::EventLoop events{8192};
    ii::runtime::CallbackScope callbacks{events};
public:
    // Explicit stops are observable even after a failed receiver. The
    // destructor only reclaims resources and cannot notify a retired view.
    void localStopIsSilentOnDestruction() {
        int observed = 0;
        {
            LanPeer peer(events);
            peer.changed.subscribe(callbacks, [&] {
                if (++observed == 1) throw 11;
            });
            peer.stop();
            peer.stop();
            CTEST_COMPARE(observed, 2);
        }
        CTEST_COMPARE(observed, 2);
    }

    // Reentering from the old host's stop notification selects the newer
    // identity; the old start cannot install another listener afterwards.
    // A synchronous file provider can close its host. Neither its result nor
    // a later final pairing notification belongs to a replacement session.
    void hostCallbackRetiresOnlyItsOwnSession() {
        LanPeer host(events), client(events);
        const auto listing = ii::json::Object{{"ok", true}, {"entries", ii::json::Array{}}};
        CTEST_CHECK(host.startHost("desktop", "Test", [&](const auto &, const auto &) {
            host.stop();
            return listing;
        }, {"127.0.0.1"}, Address::loopback()));
        CTEST_CHECK(client.join(host.createOffer(), "phone", "Fixture"));
        CTEST_WAIT_DEFAULT(!host.hosting());
        CTEST_COMPARE(host.phase(), "idle");
        client.stop();
        CTEST_CHECK(host.startHost("desktop", "Next", [listing](const auto &, const auto &) {
            return listing;
        }, {"127.0.0.1"}, Address::loopback()));
        bool stopped = false;
        web_test::SignalRecorder paired(&client, &LanPeer::paired);
        client.changed.subscribe(client.callbacks, [&] {
            if (client.connected()) { stopped = true; client.stop(); }
        });
        CTEST_CHECK(client.join(host.createOffer(), "phone", "Fixture"));
        CTEST_WAIT_DEFAULT(stopped);
        CTEST_CHECK(!client.connected());
        CTEST_COMPARE(paired.size(), 0);
    }
    void hostStartPreservesReentrantNewerHost() {
        LanPeer host(events); bool armed = true, nestedStarted = false;
        const auto handler = [](const auto &, const auto &) { return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}}; };
        host.changed.subscribe(callbacks, [&] {
            if (!armed) return;
            armed = false;
            nestedStarted = host.startHost("new-host", "New", handler, {"127.0.0.1"}, Address::loopback());
        });
        CTEST_CHECK(!host.startHost("old-host", "Old", handler, {"127.0.0.1"}, Address::loopback()));
        CTEST_CHECK(nestedStarted && host.hosting());
        LanLink link; CTEST_CHECK(LanLink::decode(host.createOffer(), &link));
        CTEST_COMPARE(link.hostId, std::string("new-host"));
    }

    // Creating an offer in response to hosting is normal and must not cause
    // the otherwise successful host start to be reported as superseded.
    void offerDuringHostNotificationKeepsStartSuccessful() {
        LanPeer host(events); bool offered = false; std::string offer;
        host.changed.subscribe(callbacks, [&] {
            if (offered || !host.hosting()) return;
            offered = true; offer = host.createOffer();
        });
        CTEST_CHECK(host.startHost("host", "Host", [](const auto &, const auto &) {
            return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}};
        }, {"127.0.0.1"}, Address::loopback()));
        LanLink link; CTEST_CHECK(LanLink::decode(offer, &link));
        CTEST_COMPARE(link.hostId, std::string("host")); CTEST_COMPARE(host.qrText(), offer);
    }

    // An observer can request a fresher offer during cancellation of the old
    // one. The older create operation must neither replace nor return it.
    void offerPreservesReentrantNewerOffer() {
        LanPeer host(events);
        CTEST_CHECK(host.startHost("host", "Host", [](const auto &, const auto &) {
            return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}};
        }, {"127.0.0.1"}, Address::loopback()));
        bool armed = true; std::string newer;
        host.changed.subscribe(callbacks, [&] {
            if (!armed) return;
            armed = false; newer = host.createOffer();
        });
        CTEST_CHECK(host.createOffer().empty()); CTEST_CHECK(!newer.empty());
        CTEST_COMPARE(host.qrText(), newer);
    }

    // A direct observer may own and destroy the local peer during stop.
    void hostStartAllowsDestructionDuringStop() {
        auto *peer = new LanPeer(events); ii::runtime::Observed<LanPeer> alive(peer);
        peer->changed.subscribe(callbacks, [&] { if (peer) { auto *old = peer; peer = nullptr; delete old; } });
        CTEST_CHECK(!peer->startHost("host", "Host", [](const auto &, const auto &) { return ii::json::Object{}; },
                                    {"127.0.0.1"}, Address::loopback()));
        CTEST_CHECK(!alive);
    }

    void idleHostSchedulesOnlyActualDeadlines() {
        LanPeer host(events);
        CTEST_CHECK(host.startHost("desktop", "Desktop", [](const auto &, const auto &) {
            return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}};
        }, {"127.0.0.1"}, Address::loopback()));
        CTEST_CHECK(!host.nextDeadline().has_value());
        CTEST_CHECK(!host.createOffer(2).empty()); CTEST_CHECK(host.nextDeadline().has_value());
        web_test::SignalRecorder changed(&host, &LanPeer::changed);
        // The wall-clock second can roll over between polling and reading
        // the countdown. Require both delivery and its value by the same limit.
        CTEST_WAIT_VERIFY(!changed.empty() && host.secondsRemaining() == 1, 1800);
        host.cancelPairing(); CTEST_CHECK(!host.nextDeadline().has_value());
    }
    void accountProofRequiredBeforeFiles(const std::string &clientKey) {
        const auto authenticate = [](LanPeer &peer, std::string key) {
            peer.setPairingAuthentication([key](const std::string &context) {
                return ii::json::Object{{"mac", std::string(fixtureMac(context,key))}};
            }, [key](const std::string &context, const ii::json::Object &proof) {
                return proof.field("mac").text() == fixtureMac(context,key);
            });
        };
        LanPeer host(events), client(events); int reads = 0;
        authenticate(host, "account-one");
        if (!clientKey.empty()) authenticate(client, clientKey);
        CTEST_CHECK(host.startHost("desktop", "Desktop", [&](const auto &, const auto &) {
            ++reads; return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}};
        }, {"127.0.0.1"}, Address::loopback()));
        CTEST_CHECK(client.join(host.createOffer(), "phone", "Phone"));
        if (clientKey == "account-one") { CTEST_WAIT_DEFAULT(client.connected()); CTEST_COMPARE(reads, 1); }
        else { CTEST_WAIT_COMPARE(client.phase(), std::string("error")); CTEST_COMPARE(reads, 0); CTEST_CHECK(host.pairedDeviceIds().empty()); }
    }
    void authenticatedClientRejectsLegacyHost() {
        LanPeer host(events), client(events);
        client.setPairingAuthentication([](const std::string &) { return ii::json::Object{{"proof", "client"}}; },
            [](const std::string &, const ii::json::Object &) { return false; });
        CTEST_CHECK(host.startHost("desktop", "Desktop", [](const auto &, const auto &) {
            return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}};
        }, {"127.0.0.1"}, Address::loopback()));
        CTEST_CHECK(client.join(host.createOffer(), "phone", "Phone"));
        CTEST_WAIT_COMPARE(client.phase(), std::string("error")); CTEST_CHECK(!client.connected());
        CTEST_WAIT_DEFAULT(host.pairedDeviceIds().empty());
    }
    void binaryFrameBoundsAndWireSavings() {
        const std::string data(256 * 1024, '\xff');
        for (const auto &message : {
            ii::json::Object{{"type", "request"}, {"payload", ii::json::Object{{"message", ii::json::Object{{"data", std::string(ii::core::encode_base64(data))}}}}}},
            ii::json::Object{{"type", "response"}, {"result", ii::json::Object{{"result", ii::json::Object{{"data", std::string(ii::core::encode_base64(data))}}}}}},
            ii::json::Object{{"type", "response"}, {"result", ii::json::Object{{"data", std::string(ii::core::encode_base64(data))}}}}
        }) {
            const auto frame = protocol::BinaryFrame::encode(message); CTEST_CHECK(!frame.empty());
            CTEST_COMPARE(protocol::BinaryFrame::decode(frame), message);
            const auto json = ii::json::serialize(message);
            CTEST_CHECK(frame.size() < json.size() * 0.76); CTEST_CHECK(frame.size() < data.size() + 256);
            std::cout << "binary frame=" << frame.size() << " json=" << json.size() << " payload=" << data.size() << std::endl;
            auto malformed = frame; malformed[0] = 'X'; CTEST_CHECK(protocol::BinaryFrame::decode(malformed).empty());
            malformed = frame; malformed[4] = '\x7f'; CTEST_CHECK(protocol::BinaryFrame::decode(malformed).empty());
            CTEST_CHECK(protocol::BinaryFrame::decode(frame.substr(0,8)).empty());
            CTEST_CHECK(protocol::BinaryFrame::decode(frame + std::string(256 * 1024, 'x')).empty());
        }
        CTEST_CHECK(protocol::BinaryFrame::encode({{"data", "not a known file path"}}).empty());
    }
    void negotiatedBinaryUploadAndDownload() {
        LanPeer host(events), client(events); const std::string bytes(256 * 1024, '\x81'); int chunks = 0;
        CTEST_CHECK(host.startHost("desktop", "Desktop", [&](const auto &, const auto &request) {
            if (request.field("op") == "list") return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}};
            const auto data = request.field("message").object().field("data").text();
            if (ii::core::decode_base64(data).value_or("") == bytes) ++chunks;
            return ii::json::Object{{"ok", true}, {"result", ii::json::Object{{"ok", true}, {"data", data}}}};
        }, {"127.0.0.1"}, Address::loopback()));
        CTEST_CHECK(client.join(host.createOffer(), "phone", "Phone")); CTEST_WAIT_DEFAULT(client.connected()); CTEST_CHECK(client.binaryTransferEnabled());
        web_test::SignalRecorder completed(&client, &LanPeer::completed);
        for (int i = 0; i < 4; ++i) CTEST_CHECK(!client.request("desktop", {{"op", "society.sync"},
            {"message", ii::json::Object{{"data", std::string(ii::core::encode_base64(bytes))}}}}).empty());
        CTEST_WAIT_COMPARE(completed.size(), 4); CTEST_COMPARE(chunks, 4);
        for (const auto &result : completed) CTEST_COMPARE(ii::core::decode_base64(std::get<1>(result).field("result").object().field("data").text()).value_or(""), bytes);
    }
    void binaryBeforePairingCannotReadFiles() {
        LanPeer host(events); int reads = 0;
        CTEST_CHECK(host.startHost("desktop", "Desktop", [&](const auto &, const auto &) {
            ++reads; return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}};
        }, {"127.0.0.1"}, Address::loopback()));
        LanLink offer; CTEST_CHECK(LanLink::decode(host.createOffer(), &offer));
        WebSocket unpaired(events); bool encodedFrameValid = false; web_test::SignalRecorder disconnected(&unpaired, &WebSocket::disconnected);
        unpaired.connected.subscribe(unpaired.callbacks, [&] {
            const auto frame = protocol::BinaryFrame::encode({{"type", "request"}, {"id", "unpaired"},
                {"payload", ii::json::Object{{"message", ii::json::Object{{"data", "YWJj"}}}}}});
            encodedFrameValid = !frame.empty(); if (encodedFrameValid) unpaired.sendBinaryMessage(frame);
        });
        unpaired.setTlsConfiguration(trustCertificate(offer.fingerprint));
        unpaired.open(std::string("wss://127.0.0.1:" + std::to_string(offer.port)));
        CTEST_WAIT_COMPARE(disconnected.size(), 1); CTEST_CHECK(encodedFrameValid); CTEST_COMPARE(reads, 0); CTEST_CHECK(host.pairedDeviceIds().empty());
    }
    void oldJsonClientsRemainCompatible() {
        LanPeer host(events); const std::string bytes(8192, 'L');
        CTEST_CHECK(host.startHost("desktop", "Desktop", [&](const auto &, const auto &request) {
            return request.field("op") == "list" ? ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}}
                : ii::json::Object{{"ok", true}, {"data", std::string(ii::core::encode_base64(bytes))}};
        }, {"127.0.0.1"}, Address::loopback()));
        LanLink offer; CTEST_CHECK(LanLink::decode(host.createOffer(), &offer));
        WebSocket old(events); web_test::SignalRecorder binary(&old, &WebSocket::binaryMessageReceived); bool paired = false, received = false;
        const auto send = [&](const ii::json::Object &value) { old.sendTextMessage(std::string(ii::json::serialize(value))); };
        old.connected.subscribe(old.callbacks, [&] { send({{"type", "pair"}, {"host", "desktop"}, {"code", offer.code}, {"peerId", "old"}, {"name", "Old"}}); });
        old.textMessageReceived.subscribe(old.callbacks, [&](const std::string &text) {
            const auto value = ii::json::read_document(text).value_or(ii::json::Item{}).object();
            if (value.field("type") == "ready") send({{"type", "confirm"}});
            if (value.field("type") == "paired") { paired = true; send({{"type", "request"}, {"id", "request"}, {"payload", ii::json::Object{{"op", "read"}}}}); }
            if (value.field("type") == "response") received = ii::core::decode_base64(value.field("result").object().field("data").text()).value_or("") == bytes;
        });
        old.setTlsConfiguration(trustCertificate(offer.fingerprint));
        old.open(std::string("wss://127.0.0.1:" + std::to_string(offer.port)));
        CTEST_WAIT_DEFAULT(paired && received); CTEST_COMPARE(binary.size(), 0);
    }
    void discoveredDeviceNeedsConfirmationBeforeFiles() {
        LanPeer host(events), client(events), wrong(events);
        int reads = 0;
        CTEST_CHECK(host.startHost("desktop", "Desktop", [&](const auto &, const auto &) {
            ++reads; return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}};
        }, {"127.0.0.1"}, Address::loopback()));
        const auto offer = host.createDeviceOffer("phone"); CTEST_CHECK(!offer.empty());
        CTEST_CHECK(wrong.join(offer, "other", "Other")); CTEST_WAIT_COMPARE(wrong.phase(), "error");
        CTEST_COMPARE(reads, 0);
        CTEST_CHECK(client.join(offer, "phone", "Phone"));
        CTEST_WAIT_COMPARE(host.phase(), "confirming"); CTEST_WAIT_COMPARE(client.phase(), "confirming");
        CTEST_CHECK(!client.connected()); CTEST_COMPARE(reads, 0);
        CTEST_COMPARE(host.verificationCode(), client.verificationCode());
        CTEST_COMPARE(host.verificationCode().size(), 14);
        CTEST_CHECK(host.confirmDevice()); CTEST_WAIT_DEFAULT(client.connected());
        CTEST_COMPARE(host.pairedDeviceIds(), std::vector<std::string>{"phone"});
        CTEST_COMPARE(client.pairedDeviceIds(), std::vector<std::string>{"desktop"});
        CTEST_COMPARE(reads, 1); CTEST_CHECK(!host.confirmDevice());
        CTEST_CHECK(host.createDeviceOffer("desktop").empty());
    }
    void discoveredDeviceCancellationClosesPendingConnection() {
        LanPeer host(events), client(events);
        CTEST_CHECK(host.startHost("desktop", "Desktop", [](const auto &, const auto &) {
            return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}};
        }, {"127.0.0.1"}, Address::loopback()));
        CTEST_CHECK(client.join(host.createDeviceOffer("phone"), "phone", "Phone"));
        CTEST_WAIT_COMPARE(host.phase(), "confirming"); host.cancelPairing();
        CTEST_WAIT_COMPARE(client.phase(), "error"); CTEST_CHECK(!client.connected());
        CTEST_CHECK(host.verificationCode().empty());
    }
    void strictLocalQr() {
        LanLink link{{"192.168.10.20", "10.0.0.8"}, 9443, "desktop", "Desktop", std::string(64, 'a'), std::string(64, 'b'), (nowMillis() + 1000 * std::int64_t(60))}, decoded;
        CTEST_CHECK(LanLink::decode(link.encode(), &decoded));
        CTEST_COMPARE(decoded.addresses, link.addresses); CTEST_COMPARE(decoded.code, link.code);
        link.name = std::string("작업실 & 100% Desktop");
        CTEST_CHECK(LanLink::decode(link.encode(), &decoded)); CTEST_COMPARE(decoded.name, link.name);
        CTEST_CHECK(!LanLink::decode(link.encode() + "&code=" + std::string(64, 'c'), &decoded));
        CTEST_CHECK(!LanLink::decode(link.encode() + "#fragment", &decoded));
        for (const auto &host : {"iisacc.com", "8.8.8.8", "0.0.0.0", "224.1.1.1", "169.254.169.254"}) {
            link.addresses = {host}; CTEST_CHECK_MESSAGE(link.encode().empty(), host);
        }
    }
    void noRelayPairingAndFiles() {
        testFiles::TemporaryDirectory root(fio::path(testDirectory()));
        testFiles::File::create(root.path()/"hello.txt","local bytes");
        FileShare share(fio::text(root.path())); LanPeer host(events), client(events), replay(events);
        CTEST_CHECK(host.startHost("desktop", "My Desktop", [&](const auto &, const auto &r) { return share.handle(r); }, {"127.0.0.1"}, Address::loopback()));
        const auto qr = host.createOffer(); CTEST_CHECK(!qr.empty());
        web_test::SignalRecorder h(&host, &LanPeer::paired); web_test::SignalRecorder c(&client, &LanPeer::paired);
        CTEST_CHECK(client.join(qr, "phone", "My iPhone"));
        CTEST_WAIT_DEFAULT(client.phase() == "paired" || client.phase() == "error");
        CTEST_CHECK_MESSAGE(client.connected(), (client.errorString()).c_str());
        CTEST_WAIT_COMPARE(c.size(), 1); CTEST_WAIT_COMPARE(h.size(), 1);
        CTEST_CHECK(host.qrText().empty()); CTEST_CHECK(client.connected()); CTEST_COMPARE(client.peerName(), "My Desktop");
        web_test::SignalRecorder response(&client, &LanPeer::completed);
        const auto id = client.request("desktop", {{"op", "read"}, {"path", "hello.txt"}, {"offset", "0"}});
        CTEST_WAIT_COMPARE(response.size(), 1); CTEST_COMPARE(std::get<0>(response[0]), id);
        const auto result = std::get<1>(response[0]); CTEST_CHECK(result["ok"].flag());
        CTEST_COMPARE(ii::core::decode_base64(result["data"].text()).value_or(""), std::string("local bytes"));
        CTEST_COMPARE(std::get<2>(response[0]), "local");
        CTEST_CHECK(replay.join(qr, "replay", "Replay")); CTEST_WAIT_COMPARE(replay.phase(), "error"); CTEST_CHECK(!replay.connected());
        host.stop(); CTEST_WAIT_DEFAULT(!client.connected());
    }
    void certificatePinMismatchNeverPairs() {
        LanPeer host(events), client(events);
        CTEST_CHECK(host.startHost("desktop", "Desktop", [](const auto &, const auto &) { return ii::json::Object{{"ok", true}, {"entries", ii::json::Array()}}; }, {"127.0.0.1"}, Address::loopback()));
        LanLink link; CTEST_CHECK(LanLink::decode(host.createOffer(), &link)); link.fingerprint = std::string(64, '0');
        web_test::SignalRecorder paired(&host, &LanPeer::paired); CTEST_CHECK(client.join(link.encode(), "phone", "Phone"));
        CTEST_WAIT_COMPARE(client.phase(), "error"); CTEST_CHECK(!client.connected()); CTEST_COMPARE(paired.size(), 0);
        CTEST_CHECK_MESSAGE(client.errorString().contains("certificate"), (client.errorString()).c_str());
    }
    void cancellationExpiryAndFilesFailure() {
        LanPeer host(events), client(events);
        CTEST_CHECK(host.startHost("desktop", "Desktop", [](const auto &, const auto &) { return ii::json::Object{{"ok", false}, {"error", "container_unavailable"}}; }, {"127.0.0.1"}, Address::loopback()));
        const auto cancelled = host.createOffer(); host.cancelPairing();
        CTEST_CHECK(client.join(cancelled, "phone", "Phone")); CTEST_WAIT_COMPARE(client.phase(), "error");
        auto qr = host.createOffer(1); CTEST_WAIT_DEFAULT(host.qrText().empty());
        CTEST_CHECK(!client.join(qr, "phone", "Phone"));
        qr = host.createOffer(); web_test::SignalRecorder paired(&host, &LanPeer::paired);
        CTEST_CHECK(client.join(qr, "phone", "Phone")); CTEST_WAIT_COMPARE(client.phase(), "error");
        CTEST_COMPARE(paired.size(), 0); CTEST_CHECK(!client.connected());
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
    LanTests tests;
    runner.run("localStopIsSilentOnDestruction", [&] { tests.localStopIsSilentOnDestruction(); });
    if (!offline)
        runner.run("hostCallbackRetiresOnlyItsOwnSession", [&] { tests.hostCallbackRetiresOnlyItsOwnSession(); });
    if (!offline)
        runner.run("hostStartPreservesReentrantNewerHost", [&] { tests.hostStartPreservesReentrantNewerHost(); });
    if (!offline)
        runner.run("offerDuringHostNotificationKeepsStartSuccessful", [&] { tests.offerDuringHostNotificationKeepsStartSuccessful(); });
    if (!offline)
        runner.run("offerPreservesReentrantNewerOffer", [&] { tests.offerPreservesReentrantNewerOffer(); });
    runner.run("hostStartAllowsDestructionDuringStop", [&] { tests.hostStartAllowsDestructionDuringStop(); });
    if (!offline)
        runner.run("idleHostSchedulesOnlyActualDeadlines", [&] { tests.idleHostSchedulesOnlyActualDeadlines(); });
    if (!offline)
        runner.run("accountProofRequiredBeforeFiles:same-account", [&] { tests.accountProofRequiredBeforeFiles(std::string("account-one")); });
    if (!offline)
        runner.run("accountProofRequiredBeforeFiles:different-account", [&] { tests.accountProofRequiredBeforeFiles(std::string("account-two")); });
    if (!offline)
        runner.run("accountProofRequiredBeforeFiles:legacy-client", [&] { tests.accountProofRequiredBeforeFiles(std::string()); });
    if (!offline)
        runner.run("authenticatedClientRejectsLegacyHost", [&] { tests.authenticatedClientRejectsLegacyHost(); });
    runner.run("binaryFrameBoundsAndWireSavings", [&] { tests.binaryFrameBoundsAndWireSavings(); });
    if (!offline)
        runner.run("negotiatedBinaryUploadAndDownload", [&] { tests.negotiatedBinaryUploadAndDownload(); });
    if (!offline)
        runner.run("binaryBeforePairingCannotReadFiles", [&] { tests.binaryBeforePairingCannotReadFiles(); });
    if (!offline)
        runner.run("oldJsonClientsRemainCompatible", [&] { tests.oldJsonClientsRemainCompatible(); });
    if (!offline)
        runner.run("discoveredDeviceNeedsConfirmationBeforeFiles", [&] { tests.discoveredDeviceNeedsConfirmationBeforeFiles(); });
    if (!offline)
        runner.run("discoveredDeviceCancellationClosesPendingConnection", [&] { tests.discoveredDeviceCancellationClosesPendingConnection(); });
    runner.run("strictLocalQr", [&] { tests.strictLocalQr(); });
    if (!offline)
        runner.run("noRelayPairingAndFiles", [&] { tests.noRelayPairingAndFiles(); });
    if (!offline)
        runner.run("certificatePinMismatchNeverPairs", [&] { tests.certificatePinMismatchNeverPairs(); });
    if (!offline)
        runner.run("cancellationExpiryAndFilesFailure", [&] { tests.cancellationExpiryAndFilesFailure(); });
    return runner.result();
}
