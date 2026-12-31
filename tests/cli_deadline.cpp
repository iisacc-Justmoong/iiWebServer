#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <cstdint>
#include <chrono>
#include <format>
#include <iiSDKCore/Runtime/Callbacks.h>
#include <iiSDKCore/Process/Process.h>
#include <future>
#include "CTestSupport.h"
#include "EventWait.h"
#include "TestPaths.h"

#include <iiWebServer.h>

// Run a real diagnostic client against an isolated account relay and host.
// The intentionally slow handler exercises a request already sent to the
// host; its delay must not be mistaken for a failure to discover that host.
static void delayedResponseReachesTheDiagnosticClient(const std::string &executable)
{
    using namespace iiWebServer; ii::runtime::EventLoop events;
    RelayServer relay([](const std::string &credential, AuthCompletion done) {
        done({credential == "alice" ? std::string("alice") : std::string(),
              (nowMillis() + 1000 * std::int64_t(60))});
    }, events);
    CTEST_CHECK(relay.listen(Address::loopback()));

    PeerOptions options;
    options.relayUrl = std::string(std::format("ws://127.0.0.1:{}",relay.port()));
    options.credential = "alice";
    options.peerId = "slow-host";
    options.name = "slow-host";
    options.localEnabled = false;
    Peer host(events);
    int requests = 0;
    CTEST_CHECK(host.start(options, [&](const auto &, const auto &) {
        ++requests;
        web_test::processFor(events, 9000);
        return ii::json::Object{{"ok", true}, {"value", "delayed"}};
    }));
    CTEST_WAIT_DEFAULT(host.isReady());

    testFiles::TemporaryDirectory work(fio::path(testDirectory()));
    auto credential=work.path()/"credential";
    testFiles::File::create(credential,"alice");
    ii::process::Launch launch;
    launch.arguments={executable,"--relay",options.relayUrl,"--credential-file",fio::text(credential),
        "--id","slow-client","--peer","slow-host","--no-local"};
    auto child=ii::process::Process::start(launch);
    CTEST_CHECK(child);
    auto result=std::async(std::launch::async,[&] {
        return child->communicate({},{.deadline=ii::core::Deadline::after(std::chrono::seconds(25)),.polling_interval=std::chrono::milliseconds(5)});
    });
    CTEST_WAIT_VERIFY(result.wait_for(std::chrono::seconds(0))==std::future_status::ready,26000);
    auto responseData=result.get();
    CTEST_CHECK(responseData && responseData->exit.code==0 && responseData->exit.reason==ii::process::ExitReason::exited);
    const std::string output(reinterpret_cast<const char*>(responseData->output.data()),responseData->output.size());
    const auto response = ii::json::read_document(output).value_or(ii::json::Item{}).object();
    CTEST_COMPARE(response.field("transport").text(), std::string("remote"));
    CTEST_CHECK(response.field("result").object().field("ok").flag());
    CTEST_COMPARE(response.field("result").object().field("value").text(), std::string("delayed"));
    CTEST_COMPARE(requests, 1);
}

int main(int argc, char **argv)
{
    if (argc != 2) return 1;
    web_test::CTestRunner runner;
    runner.run("delayedResponseReachesTheDiagnosticClient", [&] {
        delayedResponseReachesTheDiagnosticClient(std::string(argv[1]));
    });
    return runner.result();
}
