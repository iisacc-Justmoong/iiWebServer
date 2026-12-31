#include <iiJson/Document.h>
#include <string>
#include <filesystem>
#include "CTestSupport.h"
#include "TestPaths.h"
#include <iiWebServer>

using namespace iiWebServer;
namespace {
void protectedFileRouting()
{
    const auto firstRoot = testDirectory() + "/first";
    const auto secondRoot = testDirectory() + "/second";
    CTEST_CHECK(createDir(firstRoot));
    CTEST_CHECK(createDir(secondRoot));
    FileShare first(firstRoot), second(secondRoot);
    ii::json::Object state;
    HostPolicy policy;
    for (const auto &item : {ii::json::Object{{"id", "first"}, {"name", "First"}, {"root", firstRoot}, {"kind", "directory"}, {"diskId", ""}},
                             ii::json::Object{{"id", "second"}, {"name", "Second"}, {"root", secondRoot}, {"kind", "directory"}, {"diskId", ""}}}) {
        const auto result = policy.execute(state, {{"op", "register"}, {"volume", item}}, HostPolicyAuthority::Control);
        CTEST_CHECK(result.response.field("ok").flag()); state = result.state;
    }
    const ii::json::Object human{{"authenticated", true}, {"userId", "alice"}, {"deviceId", "laptop"}, {"agentId", ""}};
    auto result = policy.execute(state, {{"op", "grant"}, {"volumeId", "first"}, {"identity", human},
                                         {"permissions", ii::json::Array{"list", "read", "write"}}}, HostPolicyAuthority::Control);
    CTEST_CHECK(result.response.field("ok").flag()); state = result.state;

    // The consuming application's external orchestration makes the policy
    // decision before invoking either already-pinned FileShare. It supplies the
    // trusted identity itself and never forwards it from a remote payload.
    const auto dispatch = [&](const ii::json::Object &subject, const std::string &id, const ii::json::Object &fileRequest) {
        const auto decision = policy.execute(state, {{"op", "authorize"}, {"identity", subject},
                                                      {"volumeId", id}, {"fileOperation", fileRequest.field("op")}}, HostPolicyAuthority::Request);
        if (!decision.response.field("ok").flag()) return decision.response;
        if (id == "first") return first.handle(fileRequest);
        if (id == "second") return second.handle(fileRequest);
        return ii::json::Object{{"ok", false}, {"error", "access_denied"}};
    };
    CTEST_CHECK(dispatch(human, "first", {{"op", "write"}, {"path", "hello.txt"}, {"data", "aGVsbG8="}}).field("ok").flag());
    CTEST_CHECK(!dispatch(human, "second", {{"op", "write"}, {"path", "hello.txt"}, {"data", "aGVsbG8="}}).field("ok").flag());
    CTEST_CHECK(!std::filesystem::exists(secondRoot + "/hello.txt"));
    const auto read = dispatch(human, "first", {{"op", "read"}, {"path", "hello.txt"}});
    CTEST_CHECK(read.field("ok").flag()); CTEST_COMPARE(read.field("data").text(), std::string("aGVsbG8="));
    auto agent = human; agent.set("agentId", "assistant");
    CTEST_CHECK(!dispatch(agent, "first", {{"op", "read"}, {"path", "hello.txt"}}).field("ok").flag());
    result = policy.execute(state, {{"op", "revoke"}, {"volumeId", "first"}, {"identity", human}}, HostPolicyAuthority::Control);
    CTEST_CHECK(result.response.field("ok").flag()); state = result.state;
    CTEST_CHECK(!dispatch(human, "first", {{"op", "read"}, {"path", "hello.txt"}}).field("ok").flag());
}
}
int main()
{
    web_test::CTestRunner runner;
    runner.run("protectedFileRouting", protectedFileRouting);
    return runner.result();
}
