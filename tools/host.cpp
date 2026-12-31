#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <chrono>
#include <iiSDKCore/Core/Text/Uri.h>
#include <iiSDKCore/Runtime/Callbacks.h>
#include <WebServer.h>

#include "JsonConfig.h"
int main(int argc, char **argv) try {
    const std::vector<ii::core::Option> specification{
        {"help","Show command options.",{},{},"h"},{"relay", "Trusted WSS relay URL.", "url"}, {"id", "Stable peer identifier.", "id"},
        {"relay-ca", "PEM CA file for the relay's TLS certificate.", "path"},
        {"device-bound", "Require the relay to verify the account's device identity."},
        {"credential-file", "Private file containing the account Cookie header.", "path"},
        {"root", "Absolute directory to share.", "path"}, {"address", "Local listen address.", "ip", "127.0.0.1"},
        {"certificate", "Local TLS certificate.", "path"}, {"key", "Local TLS private key.", "path"},
        {"no-local", "Use only the remote relay transport."},
        {"peer", "Request from this peer and exit.", "id"}, {"path", "Relative path to request.", "path", ""},
        {"read", "Read a chunk instead of listing a directory."}};
    auto parser=ii::core::parse_arguments(std::vector<std::string>(argv+1,argv+argc),specification);
    if(parser.present("help")){
        std::cout<<"ii-web-server\n"<<ii::core::option_help(specification);return 0;
    }
    ii::runtime::EventLoop events(8192);
    ii::runtime::CallbackScope scope(events);
    int exitCode=0;
    const auto finish=[&](int code){exitCode=code;events.request_stop();};
    iiWebServer::PeerOptions options;
    options.credential = ii::core::trim_ascii(iiFileProvider::native::File::read(iiFileProvider::fsio::path(parser.get("credential-file")),16384)); options.relayUrl = parser.get("relay");
    if (parser.present("relay-ca")) {
        if (ii::core::parse_uri(options.relayUrl).value_or(ii::core::Uri{}).scheme != "wss" || parser.get("relay-ca").empty()) {
            std::cerr << "A relay CA requires a WSS URL and a nonempty path." << std::endl; return 2;
        }
        options.relayTls.policy.ca_file = parser.get("relay-ca");
    }
    options.peerId = parser.get("id"); options.name = options.peerId;
    options.localEnabled = !parser.present("no-local"); const auto bind = iiWebServer::Address::parse(parser.get("address"));
    if (!bind) return cli::failure("invalid_arguments"); options.listenAddress = *bind;
    options.hostFiles = parser.present("root");
    if (parser.present("certificate") || parser.present("key")) {
        options.localTls.policy.identity.certificate_chain_file = parser.get("certificate");
        options.localTls.policy.identity.private_key_file = parser.get("key");
    }
    iiWebServer::FileShare share(parser.get("root")); iiWebServer::Peer peer(events);
    if (parser.present("device-bound") && !peer.requireDeviceBinding(true)) {
        std::cerr << "Cannot require relay device binding." << std::endl; return 1;
    }
    bool announced = false, requested = false;
    ii::runtime::Alarm discoveryTimer(events);
    const auto request = [&] {
        if (!peer.isReady() || requested || !parser.present("peer")) return;
        bool found = false; for (const auto &entry : peer.peers()) if (entry.object().field("peerId") == parser.get("peer")) found = true;
        if (!found) return;
        // The discovery deadline no longer applies once a request is in
        // flight; Peer owns the separate end-to-end request deadline.
        requested = true; discoveryTimer.stop();
        peer.request(parser.get("peer"), {{"op", parser.present("read") ? "read" : "list"}, {"path", parser.get("path")}});
    };
    peer.peersChanged.subscribe(scope, request);
    peer.stateChanged.subscribe(scope, [&] {
        if (peer.isReady() && !announced && !parser.present("peer")) {
            announced = true;
            std::cout << ii::json::serialize(ii::json::Object{{"ready", true}, {"localPort", peer.localPort()}}) << std::endl;
        }
        request();
    });
    peer.completed.subscribe(scope, [&](const std::string &, const ii::json::Object &result, const std::string &transport) {
        std::cout << ii::json::serialize(ii::json::Object{{"result", result}, {"transport", transport}}) << std::endl;
        finish(result.field("ok").flag() ? 0 : 1);
    });
    if (parser.present("peer")) {
        discoveryTimer.elapsed = [&] {
            std::cout << "{\"error\":\"host_unavailable_or_timeout\"}" << std::endl; finish(1);
        };
        discoveryTimer.once(std::chrono::seconds(8));
    }
    if (!peer.start(options, [&share](const auto &, const auto &payload) { return share.handle(payload); })) {
        std::cerr << peer.errorString() << std::endl; return 1;
    }
    events.run(); return exitCode;
 } catch (const std::exception& failure) {
    // The parser may throw before input is validated. Do not echo credentials.
    return cli::failure("invalid_arguments_or_resource");
}
