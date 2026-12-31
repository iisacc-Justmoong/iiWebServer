#include <iiJson/Document.h>
#include <string>
#include <FileOperations.h>
#include "CTestSupport.h"
#include <iiWebServer>

using namespace iiWebServer;
namespace {
ii::json::Object identity(const char *user = "alice", const char *device = "laptop", const char *agent = "") {
    return {{"authenticated", true}, {"userId", user}, {"deviceId", device}, {"agentId", agent}};
}
ii::json::Object command(const char *op) { return {{"op", op}}; }
ii::json::Object volume(const char *id, const char *root, const char *kind = "directory", const char *diskId = "") {
    const std::string input = std::string(root);
    const std::string path = input.starts_with('/') ? iiFileProvider::fsio::text((std::filesystem::temp_directory_path()/iiFileProvider::fsio::path("iiwebserver-policy"+input)).lexically_normal()) : input;
    return {{"id", id}, {"name", id}, {"root", path}, {"kind", kind}, {"diskId", diskId}};
}
HostPolicyResult run(const ii::json::Object &state, ii::json::Object request) {
    const auto op = request.field("op").text();
    const auto authority = op == "observe" ? HostPolicyAuthority::Observation
        : (op == "list" || op == "authorize" || op == "status") ? HostPolicyAuthority::Request
        : HostPolicyAuthority::Control;
    return HostPolicy{}.execute(state, request, authority);
}
ii::json::Object registerVolume(const ii::json::Object &state, ii::json::Object value) {
    auto request = command("register"); request.set("volume", value);
    const auto result = run(state, request); CTEST_CHECK(result.response.field("ok").flag()); return result.state;
}
ii::json::Object grant(const ii::json::Object &state, const char *id, ii::json::Object subject, ii::json::Array permissions) {
    auto request = command("grant"); request.set("volumeId", id); request.set("identity", subject); request.set("permissions", permissions);
    const auto result = run(state, request); CTEST_CHECK(result.response.field("ok").flag()); return result.state;
}
HostPolicyResult authorize(const ii::json::Object &state, const char *id, ii::json::Object subject, const char *operation) {
    return run(state, {{"op", "authorize"}, {"volumeId", id}, {"identity", subject}, {"fileOperation", operation}});
}
void registrationAndIsolation() {
    ii::json::Object state;
    state = registerVolume(state, volume("photos", "/srv/photos"));
    state = registerVolume(state, volume("disk", "/mnt/disk", "disk", "disk-serial"));
    const auto old = state;
    const auto forged = HostPolicy{}.execute(state, {{"op", "register"}, {"volume", volume("forged", "/new")}}, HostPolicyAuthority::Request);
    CTEST_CHECK(!forged.response.field("ok").flag()); CTEST_CHECK(forged.state == state);
    const auto forgedObservation = HostPolicy{}.execute(state, {{"op", "grant"}}, HostPolicyAuthority::Observation);
    CTEST_CHECK(!forgedObservation.response.field("ok").flag());
    auto duplicate = run(state, {{"op", "register"}, {"volume", volume("photos", "/other")}});
    CTEST_CHECK(!duplicate.response.field("ok").flag()); CTEST_CHECK(duplicate.state == old);
    auto overlap = run(state, {{"op", "register"}, {"volume", volume("child", "/srv/photos/nested")}});
    CTEST_CHECK(!overlap.response.field("ok").flag()); CTEST_CHECK(overlap.state == old);
    auto disk = run(state, {{"op", "register"}, {"volume", volume("other", "/other", "disk", "")}});
    CTEST_CHECK(!disk.response.field("ok").flag());
    auto relative = run(state, {{"op", "register"}, {"volume", volume("other", "relative")}});
    CTEST_CHECK(!relative.response.field("ok").flag());
}
void exactIdentityAndRevocation() {
    auto state = registerVolume({}, volume("photos", "/srv/photos"));
    state = registerVolume(state, volume("disk", "/mnt/disk", "disk", "disk-serial"));
    state = grant(state, "photos", identity(), ii::json::Array{"list", "read"});
    CTEST_CHECK(authorize(state, "photos", identity(), "list").response.field("ok").flag());
    CTEST_CHECK(authorize(state, "photos", identity(), "stat").response.field("ok").flag());
    CTEST_CHECK(authorize(state, "photos", identity(), "read").response.field("ok").flag());
    CTEST_CHECK(!authorize(state, "photos", identity(), "write").response.field("ok").flag());
    CTEST_CHECK(!authorize(state, "photos", identity("alice", "other"), "read").response.field("ok").flag());
    CTEST_CHECK(!authorize(state, "photos", identity("alice", "laptop", "agent"), "read").response.field("ok").flag());
    CTEST_CHECK(!authorize(state, "disk", identity(), "read").response.field("ok").flag());
    auto untrusted = identity(); untrusted.set("authenticated", false);
    CTEST_CHECK(!authorize(state, "photos", untrusted, "read").response.field("ok").flag());
    CTEST_CHECK(!authorize(state, "photos", identity(), "delete").response.field("ok").flag());
    auto listing = run(state, {{"op", "list"}, {"identity", identity()}}).response;
    const auto listed = listing.field("volumes").array(); CTEST_CHECK(listed.size() == 1);
    CTEST_CHECK(!listed[0].object().contains("root")); CTEST_CHECK(!listed[0].object().contains("diskId"));
    auto removed = run(state, {{"op", "unregister"}, {"volumeId", "photos"}}); CTEST_CHECK(removed.response.field("ok").flag());
    state = registerVolume(removed.state, volume("photos", "/srv/photos"));
    CTEST_CHECK(!authorize(state, "photos", identity(), "read").response.field("ok").flag());
}
void monitoringAndMalformedState() {
    auto state = registerVolume({}, volume("disk", "/mnt/disk", "disk", "serial"));
    state = grant(state, "disk", identity(), ii::json::Array{"monitor"});
    ii::json::Object status{{"connected", true}, {"totalBytes", "1000"}, {"availableBytes", "250"}, {"health", "warning"}};
    auto observed = run(state, {{"op", "observe"}, {"volumeId", "disk"}, {"status", status}});
    CTEST_CHECK(observed.response.field("ok").flag());
    auto checked = run(observed.state, {{"op", "status"}, {"volumeId", "disk"}, {"identity", identity()}});
    CTEST_CHECK(checked.response.field("status").object() == status);
    CTEST_CHECK(!run(observed.state, {{"op", "status"}, {"volumeId", "disk"}, {"identity", identity("bob")}}).response.field("ok").flag());
    status.set("availableBytes", "1001");
    auto invalid = run(observed.state, {{"op", "observe"}, {"volumeId", "disk"}, {"status", status}});
    CTEST_CHECK(!invalid.response.field("ok").flag()); CTEST_CHECK(invalid.state == observed.state);
    auto malformed = run({{"volumes", "not-an-array"}}, {{"op", "list"}, {"identity", identity()}});
    CTEST_CHECK(!malformed.response.field("ok").flag());
}
}
int main() {
    web_test::CTestRunner runner;
    runner.run("registrationAndIsolation", registrationAndIsolation);
    runner.run("exactIdentityAndRevocation", exactIdentityAndRevocation);
    runner.run("monitoringAndMalformedState", monitoringAndMalformedState);
    return runner.result();
}
