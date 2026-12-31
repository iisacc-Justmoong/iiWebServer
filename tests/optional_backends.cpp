#include <iiSDKCore/Runtime/Callbacks.h>
#include "EventWait.h"
#include "iiWebServer.h"

#include <iostream>
#include <stdexcept>
#include <string>

#define CHECK(expression) \
    do { \
        if (!(expression)) \
            throw std::runtime_error(std::string(__FILE__) + ":" + \
                                     std::to_string(__LINE__) + ": " + #expression); \
    } while (false)

namespace {
void featureConfigurationMatchesLinkedArtifact()
{
    using namespace iiWebServer; ii::runtime::EventLoop events;
    CHECK(!FileTransfer::backendVersion().empty() == bool(TEST_CURL_ENABLED));
    CHECK(!FileTransfer::protocols().empty() == bool(TEST_CURL_ENABLED));
    if (!TEST_CURL_ENABLED) {
        FileTransfer transfer(events);
        ii::runtime::CallbackScope listener(events);
        int count = 0;
        std::string error;
        transfer.finished.subscribe(listener, [&](const std::string&, const TransferResult& result) {
                             ++count;
                             error = result.error;
                             
                         });
        
        transfer.start({});
        if(!count)web_test::waitFor(events,[&]{return count!=0;},5000);
        CHECK(count == 1);
        CHECK(error == "backend_unavailable");
    }
    StorageBridgeOptions backend;
    backend.executable = "/nonexistent/iiWebServer-fixture-rclone";
    StorageBridge storage(backend, events);
    ii::runtime::CallbackScope listener(events);
    int count = 0;
    std::string error;
    storage.finished.subscribe(listener, [&](const std::string&, const StorageResult& result) {
                         ++count;
                         error = result.error;
                         
                     });
    
    storage.start({StorageOperation::Providers});
    if(!count)web_test::waitFor(events,[&]{return count!=0;},5000);
    CHECK(count == 1);
    CHECK(error == (TEST_PROCESS_ENABLED ? "backend_unavailable" : "external_backend_disabled"));
    FileProtocolServer server(backend, events);
    CHECK(!server.start({}));
    CHECK(server.errorString() == (TEST_PROCESS_ENABLED ? "backend_unavailable" : "external_backend_disabled"));
}
} // namespace

int main(int argc, char** argv)
{
    try {
        featureConfigurationMatchesLinkedArtifact();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "featureConfigurationMatchesLinkedArtifact: " << error.what() << '\n';
        return 1;
    }
}
