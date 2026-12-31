#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include <cstdint>
#include <iiSDKCore/Runtime/Callbacks.h>
#include <iiWebServer.h>

#include "JsonConfig.h"
int main(int argc, char **argv) try {
    const std::vector<ii::core::Option> specification{
        {"help","Show command options.",{},{},"h"},{"address", "Listen address requiring TLS on public interfaces.", "address", "127.0.0.1","a"},
        {"port","Listen port.","port","9443","p"},
        {"session-url", "Trusted account session verification endpoint.", "url", "https://iisacc.com/Account/GraphQL"},
        {"certificate", "PEM TLS certificate chain.", "path"}, {"key", "PEM TLS private key.", "path"},
        {"device-bound", "Require the account authority to verify each peer's device identity."},{"version","Print the SDK version.",{},{},"v"}};
    auto parser=ii::core::parse_arguments(std::vector<std::string>(argv+1,argv+argc),specification);
    if(parser.present("help")){
        std::cout<<"ii-server-relay\n"<<ii::core::option_help(specification);return 0;
    }
    ii::runtime::EventLoop events(8192);
    ii::runtime::CallbackScope scope(events);
    int exitCode=0;
    const auto finish=[&](int code){exitCode=code;events.request_stop();};
    if(parser.present("version")){std::cout<<IIWEBSERVER_VERSION<<std::endl;return 0;}
    iiWebServer::TlsConfiguration tls;
    if (parser.present("certificate") || parser.present("key")) {
        tls.policy.identity.certificate_chain_file = parser.get("certificate");
        tls.policy.identity.private_key_file = parser.get("key");
    }
    const auto port = ii::core::parse_integer<std::uint16_t>(parser.get("port"));
    const auto address = iiWebServer::Address::parse(parser.get("address")); if (!port || !address) return cli::failure("invalid_arguments");
    iiWebServer::SessionAuthenticator auth(parser.get("session-url"),events);
    std::unique_ptr<iiWebServer::RelayServer> server;
    if (parser.present("device-bound")) {
        iiWebServer::DeviceAuthenticator verify = [&](const auto &credential, auto done) { auth.authenticateDevice(credential, std::move(done)); };
        server = std::make_unique<iiWebServer::RelayServer>(std::move(verify), iiWebServer::RelayServer::DeviceBound,events);
    } else {
        iiWebServer::Authenticator verify = [&](const auto &credential, auto done) { auth.authenticate(credential, std::move(done)); };
        server = std::make_unique<iiWebServer::RelayServer>(std::move(verify),events);
    }
    if (!server->listen(*address,*port,tls)) { std::cerr << server->errorString() << std::endl; return 1; }
    std::cout << "iiWebServer relay listening on " << std::string(address->string()) << ':' << server->port() << std::endl;
    events.run(); return exitCode;
 } catch (const std::exception& failure) {
    // The parser may throw before input is validated. Do not echo credentials.
    return cli::failure("invalid_arguments_or_resource");
}
