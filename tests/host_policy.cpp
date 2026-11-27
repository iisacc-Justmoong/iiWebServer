#include "CTestSupport.h"
#include <iiWebServer>
#include <QDir>
#include <QJsonArray>
#include <QJsonObject>

using namespace iiWebServer;
namespace {
QJsonObject identity(const char *user = "alice", const char *device = "laptop", const char *agent = "") {
    return {{"authenticated", true}, {"userId", user}, {"deviceId", device}, {"agentId", agent}};
}
QJsonObject command(const char *op) { return {{"op", op}}; }
QJsonObject volume(const char *id, const char *root, const char *kind = "directory", const char *diskId = "") {
    const QString input = QString::fromUtf8(root);
    const QString path = input.startsWith('/') ? QDir::cleanPath(QDir::tempPath() + "/iiwebserver-policy" + input) : input;
    return {{"id", id}, {"name", id}, {"root", path}, {"kind", kind}, {"diskId", diskId}};
}
HostPolicyResult run(const QJsonObject &state, QJsonObject request) {
    const auto op = request.value("op").toString();
    const auto authority = op == "observe" ? HostPolicyAuthority::Observation
        : (op == "list" || op == "authorize" || op == "status") ? HostPolicyAuthority::Request
        : HostPolicyAuthority::Control;
    return HostPolicy{}.execute(state, request, authority);
}
QJsonObject registerVolume(const QJsonObject &state, QJsonObject value) {
    auto request = command("register"); request.insert("volume", value);
    const auto result = run(state, request); CTEST_CHECK(result.response.value("ok").toBool()); return result.state;
}
QJsonObject grant(const QJsonObject &state, const char *id, QJsonObject subject, QJsonArray permissions) {
    auto request = command("grant"); request.insert("volumeId", id); request.insert("identity", subject); request.insert("permissions", permissions);
    const auto result = run(state, request); CTEST_CHECK(result.response.value("ok").toBool()); return result.state;
}
HostPolicyResult authorize(const QJsonObject &state, const char *id, QJsonObject subject, const char *operation) {
    return run(state, {{"op", "authorize"}, {"volumeId", id}, {"identity", subject}, {"fileOperation", operation}});
}
void registrationAndIsolation() {
    QJsonObject state;
    state = registerVolume(state, volume("photos", "/srv/photos"));
    state = registerVolume(state, volume("disk", "/mnt/disk", "disk", "disk-serial"));
    const auto old = state;
    const auto forged = HostPolicy{}.execute(state, {{"op", "register"}, {"volume", volume("forged", "/new")}}, HostPolicyAuthority::Request);
    CTEST_CHECK(!forged.response.value("ok").toBool()); CTEST_CHECK(forged.state == state);
    const auto forgedObservation = HostPolicy{}.execute(state, {{"op", "grant"}}, HostPolicyAuthority::Observation);
    CTEST_CHECK(!forgedObservation.response.value("ok").toBool());
    auto duplicate = run(state, {{"op", "register"}, {"volume", volume("photos", "/other")}});
    CTEST_CHECK(!duplicate.response.value("ok").toBool()); CTEST_CHECK(duplicate.state == old);
    auto overlap = run(state, {{"op", "register"}, {"volume", volume("child", "/srv/photos/nested")}});
    CTEST_CHECK(!overlap.response.value("ok").toBool()); CTEST_CHECK(overlap.state == old);
    auto disk = run(state, {{"op", "register"}, {"volume", volume("other", "/other", "disk", "")}});
    CTEST_CHECK(!disk.response.value("ok").toBool());
    auto relative = run(state, {{"op", "register"}, {"volume", volume("other", "relative")}});
    CTEST_CHECK(!relative.response.value("ok").toBool());
}
void exactIdentityAndRevocation() {
    auto state = registerVolume({}, volume("photos", "/srv/photos"));
    state = registerVolume(state, volume("disk", "/mnt/disk", "disk", "disk-serial"));
    state = grant(state, "photos", identity(), QJsonArray{"list", "read"});
    CTEST_CHECK(authorize(state, "photos", identity(), "list").response.value("ok").toBool());
    CTEST_CHECK(authorize(state, "photos", identity(), "stat").response.value("ok").toBool());
    CTEST_CHECK(authorize(state, "photos", identity(), "read").response.value("ok").toBool());
    CTEST_CHECK(!authorize(state, "photos", identity(), "write").response.value("ok").toBool());
    CTEST_CHECK(!authorize(state, "photos", identity("alice", "other"), "read").response.value("ok").toBool());
    CTEST_CHECK(!authorize(state, "photos", identity("alice", "laptop", "agent"), "read").response.value("ok").toBool());
    CTEST_CHECK(!authorize(state, "disk", identity(), "read").response.value("ok").toBool());
    auto untrusted = identity(); untrusted.insert("authenticated", false);
    CTEST_CHECK(!authorize(state, "photos", untrusted, "read").response.value("ok").toBool());
    CTEST_CHECK(!authorize(state, "photos", identity(), "delete").response.value("ok").toBool());
    auto listing = run(state, {{"op", "list"}, {"identity", identity()}}).response;
    const auto listed = listing.value("volumes").toArray(); CTEST_CHECK(listed.size() == 1);
    CTEST_CHECK(!listed[0].toObject().contains("root")); CTEST_CHECK(!listed[0].toObject().contains("diskId"));
    auto removed = run(state, {{"op", "unregister"}, {"volumeId", "photos"}}); CTEST_CHECK(removed.response.value("ok").toBool());
    state = registerVolume(removed.state, volume("photos", "/srv/photos"));
    CTEST_CHECK(!authorize(state, "photos", identity(), "read").response.value("ok").toBool());
}
void monitoringAndMalformedState() {
    auto state = registerVolume({}, volume("disk", "/mnt/disk", "disk", "serial"));
    state = grant(state, "disk", identity(), QJsonArray{"monitor"});
    QJsonObject status{{"connected", true}, {"totalBytes", "1000"}, {"availableBytes", "250"}, {"health", "warning"}};
    auto observed = run(state, {{"op", "observe"}, {"volumeId", "disk"}, {"status", status}});
    CTEST_CHECK(observed.response.value("ok").toBool());
    auto checked = run(observed.state, {{"op", "status"}, {"volumeId", "disk"}, {"identity", identity()}});
    CTEST_CHECK(checked.response.value("status").toObject() == status);
    CTEST_CHECK(!run(observed.state, {{"op", "status"}, {"volumeId", "disk"}, {"identity", identity("bob")}}).response.value("ok").toBool());
    status.insert("availableBytes", "1001");
    auto invalid = run(observed.state, {{"op", "observe"}, {"volumeId", "disk"}, {"status", status}});
    CTEST_CHECK(!invalid.response.value("ok").toBool()); CTEST_CHECK(invalid.state == observed.state);
    auto malformed = run({{"volumes", "not-an-array"}}, {{"op", "list"}, {"identity", identity()}});
    CTEST_CHECK(!malformed.response.value("ok").toBool());
}
}
int main() {
    web_test::CTestRunner runner;
    runner.run("registrationAndIsolation", registrationAndIsolation);
    runner.run("exactIdentityAndRevocation", exactIdentityAndRevocation);
    runner.run("monitoringAndMalformedState", monitoringAndMalformedState);
    return runner.result();
}
