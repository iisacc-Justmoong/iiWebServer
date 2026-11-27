#include "CTestSupport.h"
#include "TestPaths.h"
#include <iiWebServer>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>

using namespace iiWebServer;
namespace {
void protectedFileRouting()
{
    const auto firstRoot = QDir::fromNativeSeparators(testDirectory()) + "/first";
    const auto secondRoot = QDir::fromNativeSeparators(testDirectory()) + "/second";
    CTEST_CHECK(QDir().mkpath(firstRoot));
    CTEST_CHECK(QDir().mkpath(secondRoot));
    FileShare first(firstRoot), second(secondRoot);
    QJsonObject state;
    HostPolicy policy;
    for (const auto &item : {QJsonObject{{"id", "first"}, {"name", "First"}, {"root", firstRoot}, {"kind", "directory"}, {"diskId", ""}},
                             QJsonObject{{"id", "second"}, {"name", "Second"}, {"root", secondRoot}, {"kind", "directory"}, {"diskId", ""}}}) {
        const auto result = policy.execute(state, {{"op", "register"}, {"volume", item}}, HostPolicyAuthority::Control);
        CTEST_CHECK(result.response.value("ok").toBool()); state = result.state;
    }
    const QJsonObject human{{"authenticated", true}, {"userId", "alice"}, {"deviceId", "laptop"}, {"agentId", ""}};
    auto result = policy.execute(state, {{"op", "grant"}, {"volumeId", "first"}, {"identity", human},
                                         {"permissions", QJsonArray{"list", "read", "write"}}}, HostPolicyAuthority::Control);
    CTEST_CHECK(result.response.value("ok").toBool()); state = result.state;

    // The consuming application's external orchestration makes the policy
    // decision before invoking either already-pinned FileShare. It supplies the
    // trusted identity itself and never forwards it from a remote payload.
    const auto dispatch = [&](const QJsonObject &subject, const QString &id, const QJsonObject &fileRequest) {
        const auto decision = policy.execute(state, {{"op", "authorize"}, {"identity", subject},
                                                      {"volumeId", id}, {"fileOperation", fileRequest.value("op")}}, HostPolicyAuthority::Request);
        if (!decision.response.value("ok").toBool()) return decision.response;
        if (id == "first") return first.handle(fileRequest);
        if (id == "second") return second.handle(fileRequest);
        return QJsonObject{{"ok", false}, {"error", "access_denied"}};
    };
    CTEST_CHECK(dispatch(human, "first", {{"op", "write"}, {"path", "hello.txt"}, {"data", "aGVsbG8="}}).value("ok").toBool());
    CTEST_CHECK(!dispatch(human, "second", {{"op", "write"}, {"path", "hello.txt"}, {"data", "aGVsbG8="}}).value("ok").toBool());
    CTEST_CHECK(!QFile::exists(secondRoot + "/hello.txt"));
    const auto read = dispatch(human, "first", {{"op", "read"}, {"path", "hello.txt"}});
    CTEST_CHECK(read.value("ok").toBool()); CTEST_COMPARE(read.value("data").toString(), QString("aGVsbG8="));
    auto agent = human; agent.insert("agentId", "assistant");
    CTEST_CHECK(!dispatch(agent, "first", {{"op", "read"}, {"path", "hello.txt"}}).value("ok").toBool());
    result = policy.execute(state, {{"op", "revoke"}, {"volumeId", "first"}, {"identity", human}}, HostPolicyAuthority::Control);
    CTEST_CHECK(result.response.value("ok").toBool()); state = result.state;
    CTEST_CHECK(!dispatch(human, "first", {{"op", "read"}, {"path", "hello.txt"}}).value("ok").toBool());
}
}
int main()
{
    web_test::CTestRunner runner;
    runner.run("protectedFileRouting", protectedFileRouting);
    return runner.result();
}
