#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <chrono>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "StorageBridge.h"
#include "JsonConfig.h"
#include <csignal>

using namespace iiWebServer;
namespace { volatile std::sig_atomic_t interrupted = 0; void interrupt(int) { interrupted = 1; } }
int main(int argc, char **argv) try {
    const std::vector<ii::core::Option> specification{
        {"help","Show command options.",{},{},"h"},{"config", "Owner-only JSON containing backend and operation/server settings.", "file"},
        {"serve", "Run the configured file server until interrupted."}};
    auto parser=ii::core::parse_arguments(std::vector<std::string>(argv+1,argv+argc),specification);
    if(parser.present("help")){
        std::cout<<"ii-storage\n"<<ii::core::option_help(specification);return 0;
    }
    ii::runtime::EventLoop events(8192);
    ii::runtime::CallbackScope scope(events);
    int exitCode=0;
    const auto finish=[&](int code){exitCode=code;events.request_stop();};
    std::string error;
    const auto config = cli::readPrivateObject(parser.get("config"), error);
    if (!error.empty()) return cli::failure(error);
    const auto b = config["backend"].object();
    StorageBridgeOptions backend{b["executable"].text(), b["configFile"].text(),
        b["configPassword"].text(), b["runtimeDirectory"].text()};
    backend.ftpPythonExecutable = b["ftpPythonExecutable"].text();
    backend.ftpServerScript = b["ftpServerScript"].text();
    std::signal(SIGINT, interrupt); std::signal(SIGTERM, interrupt);
    ii::runtime::Alarm timer(events); timer.repeat(std::chrono::milliseconds(100));
    if (parser.present("serve")) {
        const auto o = config["server"].object();
        FileServerOptions options;
        const std::map<std::string, FileServerProtocol> protocols{{"http", FileServerProtocol::Http}, {"https", FileServerProtocol::Https},
            {"webdav", FileServerProtocol::WebDav}, {"webdavs", FileServerProtocol::WebDavs}, {"ftp", FileServerProtocol::Ftp},
            {"ftps", FileServerProtocol::Ftps}, {"sftp", FileServerProtocol::Sftp}, {"s3", FileServerProtocol::S3},
            {"ftpes", FileServerProtocol::FtpES},
            {"s3s", FileServerProtocol::S3Tls}, {"restic", FileServerProtocol::Restic}, {"restics", FileServerProtocol::ResticTls},
            {"nfs", FileServerProtocol::Nfs}};
        const auto protocol = o["protocol"].text();
        if (!protocols.contains(protocol)) return cli::failure("unsupported_protocol");
        options.protocol = protocols.at(protocol);
        options.root = o["root"].text();
        const auto address = iiWebServer::Address::parse(o["address"].text("127.0.0.1"));
        if (!address) return 2; options.address = *address;
        const auto port = o["port"].int32();
        if (port < 1 || port > 65535) return cli::failure("invalid_port");
        options.port = std::uint16_t(port);
        options.username = o["username"].text(); options.password = o["password"].text();
        options.certificate = o["certificate"].text(); options.privateKey = o["privateKey"].text();
        options.authorizedKeys = o["authorizedKeys"].text(); options.readOnly = o["readOnly"].flag(true);
        options.allowCleartext = o["allowCleartext"].flag(false);
        options.passivePorts = o["passivePorts"].text(options.passivePorts); options.publicAddress = o["publicAddress"].text();
        FileProtocolServer server(backend,events);
        server.started.subscribe(scope, [] { cli::print({{"launched", true}}); });
        server.failed.subscribe(scope, [&](const std::string &error) { cli::failure(error); finish(1); });
        server.stopped.subscribe(scope, [&] { if (interrupted) finish(0); });
        timer.elapsed = [&] { if (interrupted) server.stop(); };
        if (!server.start(options)) return cli::failure(server.errorString());
        events.run(); return exitCode;
    }
    const auto o = config["request"].object();
    const std::map<std::string, StorageOperation> operations{{"providers", StorageOperation::Providers}, {"list", StorageOperation::List},
        {"stat", StorageOperation::Stat}, {"copy-file", StorageOperation::CopyFile}, {"copy-directory", StorageOperation::CopyDirectory},
        {"mkdir", StorageOperation::MakeDirectory}, {"remove-file", StorageOperation::RemoveFile}, {"check", StorageOperation::Check}};
    if (!operations.contains(o["operation"].text())) return cli::failure("unsupported_operation");
    StorageRequest request{operations.at(o["operation"].text()), o["source"].text(), o["destination"].text(),
        o["overwrite"].flag(false), o["timeoutMs"].int32(300000)};
    StorageBridge bridge(backend,events);
    bridge.finished.subscribe(scope, [&](const std::string &, const StorageResult &r) {
        cli::print({{"ok", r.ok}, {"cancelled", r.cancelled}, {"error", r.error}, {"exitCode", r.exitCode}, {"data", r.data}});
        finish(r.ok ? 0 : 1);
    });
    const auto id = bridge.start(request);
    timer.elapsed = [&] { if (interrupted) bridge.cancel(id); };
    events.run(); return exitCode;
 } catch (const std::exception& failure) {
    // The parser may throw before input is validated. Do not echo credentials.
    return cli::failure("invalid_arguments_or_resource");
}
