#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>
#include <cstdint>
#include <chrono>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "Transfer.h"
#include "JsonConfig.h"
#include <csignal>

using namespace iiWebServer;
namespace { volatile std::sig_atomic_t interrupted = 0; void interrupt(int) { interrupted = 1; } }
int main(int argc, char **argv) try {
    const std::vector<ii::core::Option> specification{
        {"help","Show command options.",{},{},"h"},{"capabilities", "Print the linked backend and available protocols as JSON."},
        {"request", "Owner-only JSON transfer request (credentials are never command-line flags).", "file"}};
    auto parser=ii::core::parse_arguments(std::vector<std::string>(argv+1,argv+argc),specification);
    if(parser.present("help")){
        std::cout<<"ii-file-transfer\n"<<ii::core::option_help(specification);return 0;
    }
    ii::runtime::EventLoop events(8192);
    ii::runtime::CallbackScope scope(events);
    int exitCode=0;
    const auto finish=[&](int code){exitCode=code;events.request_stop();};
    if (parser.present("capabilities")) {
        ii::json::Array protocols;
        for (const auto &p : FileTransfer::protocols()) protocols.push_back(ii::json::Object{
            {"scheme", p.scheme}, {"download", p.download}, {"upload", p.upload}, {"list", p.list}, {"encrypted", p.encrypted}});
        cli::print({{"backend", FileTransfer::backendVersion()}, {"protocols", protocols},
                    {"httpVersions", ii::json::string_array(FileTransfer::httpVersions())}}); return 0;
    }
    std::string error;
    const auto object = cli::readPrivateObject(parser.get("request"), error);
    if (!error.empty()) return cli::failure(error);
    TransferRequest request;
    const auto operation = object["operation"].text();
    if (operation == "download") request.operation = TransferOperation::Download;
    else if (operation == "upload") request.operation = TransferOperation::Upload;
    else if (operation == "list") request.operation = TransferOperation::List;
    else return cli::failure("unsupported_operation");
    request.url = object["url"].text();
    request.localPath = object["localPath"].text();
    request.username = object["username"].text();
    request.password = object["password"].text();
    request.bearerToken = object["bearerToken"].text();
    request.caFile = object["caFile"].text();
    request.clientCertificate = object["clientCertificate"].text();
    request.clientKey = object["clientKey"].text();
    request.sshKnownHosts = object["sshKnownHosts"].text();
    request.sshPrivateKey = object["sshPrivateKey"].text();
    request.sshPublicKey = object["sshPublicKey"].text();
    request.keyPassword = object["keyPassword"].text();
    request.awsSigV4 = object["awsSigV4"].text();
    request.httpVersion = object["httpVersion"].text();
    request.allowCleartext = object["allowCleartext"].flag(false);
    if (object.contains("maximumBytes")) {
        request.maximumBytes = ii::core::parse_integer<std::int64_t>(object["maximumBytes"].text()).value_or(-1);
        if (request.maximumBytes < 0) return cli::failure("invalid_maximum_bytes");
    }
    request.expectedSha256 = object["expectedSha256"].text();
    request.timeoutMs = object["timeoutMs"].int32(request.timeoutMs);
    request.connectTimeoutMs = object["connectTimeoutMs"].int32(request.connectTimeoutMs);
    FileTransfer transfer(events);
    transfer.finished.subscribe(scope, [&](const std::string &, const TransferResult &r) {
        cli::print({{"ok", r.ok}, {"cancelled", r.cancelled}, {"error", r.error}, {"protocol", r.protocol},
            {"bytes", std::to_string(r.bytes)}, {"sha256", std::string(r.sha256)}, {"responseCode", r.responseCode},
            {"httpVersion", r.httpVersion}});
        finish(r.ok ? 0 : 1);
    });
    const auto id = transfer.start(request);
    std::signal(SIGINT, interrupt); std::signal(SIGTERM, interrupt);
    ii::runtime::Alarm timer(events);
    timer.elapsed = [&] { if (interrupted) transfer.cancel(id); };
    timer.repeat(std::chrono::milliseconds(100));
    events.run(); return exitCode;
 } catch (const std::exception& failure) {
    // The parser may throw before input is validated. Do not echo credentials.
    return cli::failure("invalid_arguments_or_resource");
}
