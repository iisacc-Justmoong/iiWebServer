#include <string>
#include <vector>
#include <filesystem>
#include <algorithm>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "SignalRecorder.h"
#include <iiSDKCore/Process/Process.h>
#include "TestPaths.h"
#include "StorageBridge.h"
#include "CTestSupport.h"

using namespace iiWebServer;
class StorageBridgeTests final {
    ii::runtime::EventLoop events{8192};
    ii::runtime::CallbackScope callbacks{events};
public:
    void actualCatalogueAndFileOperations();
    void rejectUnsafeConfiguration();
    void serverRequiresAuthentication();
};
static StorageResult run(StorageBridge &bridge, const StorageRequest &request) {
    web_test::SignalRecorder recorder(&bridge,&StorageBridge::finished);
    const auto id=bridge.start(request);
    if(!recorder.wait(30000))return {false, false, -1, "test_timeout"};
    const auto count=recorder.size();
    const auto& [responseId,response]=recorder[0];
    if (count != 1 || responseId != id) return {false, false, -1, "test_timeout"};
    return response;
}
void StorageBridgeTests::actualCatalogueAndFileOperations() {
    const auto executable = std::string(std::getenv("IIWEBSERVER_TEST_RCLONE")?std::getenv("IIWEBSERVER_TEST_RCLONE"):"");
    if (executable.empty()) throw web_test::Skip("Set IIWEBSERVER_TEST_RCLONE for real backend integration tests");
    testFiles::TemporaryDirectory dir(fio::path(testDirectory()));
    CTEST_CHECK(dir.isValid());
    StorageBridge bridge({executable, {}, {}, fio::text(dir.path())}, events);
    auto providers = run(bridge, {StorageOperation::Providers});
    CTEST_CHECK_MESSAGE(providers.ok, providers.error.c_str());
    CTEST_CHECK(providers.data.is_array());
    std::vector<std::string> names;
    for (const auto &value : providers.data.array()) names.push_back(value.object()["Name"].text());
    for (const auto &name : {"sftp", "smb", "s3", "webdav", "ftp", "azureblob", "drive"}) CTEST_CHECK(std::ranges::contains(names,name));
    const auto source=dir.path()/"model.bin";
    const std::string bytes(1500000,char(0xff));
    testFiles::File::create(source,bytes);
    CTEST_COMPARE(std::filesystem::file_size(source),bytes.size());
    const auto destination = fio::text(dir.path()/fio::path("out.bin"));
    auto copied = run(bridge, {StorageOperation::CopyFile, fio::text(source), destination});
    CTEST_CHECK_MESSAGE(copied.ok, copied.error.c_str());
    CTEST_COMPARE(testFiles::File::read(fio::path(destination)),bytes);
    auto stat = run(bridge, {StorageOperation::Stat, destination});
    CTEST_CHECK_MESSAGE(stat.ok, stat.error.c_str());
    CTEST_COMPARE(stat.data.object()["Size"].integer(), bytes.size());
    auto list = run(bridge, {StorageOperation::List, fio::text(dir.path())});
    CTEST_CHECK(list.ok); CTEST_CHECK(list.data.is_array());
    testFiles::File::write(source,"changed");
    CTEST_CHECK(run(bridge, {StorageOperation::CopyFile, fio::text(source), destination}).ok);
    CTEST_COMPARE(testFiles::File::read(fio::path(destination)),bytes);
    auto removed = run(bridge, {StorageOperation::RemoveFile, destination});
    CTEST_CHECK(removed.ok); CTEST_CHECK(!std::filesystem::exists(fio::path(destination)));
}
void StorageBridgeTests::rejectUnsafeConfiguration() {
    testFiles::TemporaryDirectory dir(fio::path(testDirectory()));
    StorageBridge missing({fio::text(dir.path()/fio::path("missing-rclone")), {}, {}, fio::text(dir.path())}, events);
    CTEST_COMPARE(run(missing, {StorageOperation::Providers}).error, "backend_unavailable");
    const auto executable = std::string(std::getenv("IIWEBSERVER_TEST_RCLONE")?std::getenv("IIWEBSERVER_TEST_RCLONE"):"");
    if (executable.empty()) return;
    StorageBridge bridge({executable, {}, {}, fio::text(dir.path())}, events);
    CTEST_COMPARE(run(bridge, {StorageOperation::List, "--config=/private/file"}).error, "invalid_location");
    CTEST_COMPARE(run(bridge, {StorageOperation::List, ":sftp,host=example.com:/"}).error, "invalid_location");
    CTEST_COMPARE(run(bridge, {StorageOperation::List, "remote:path"}).error, "explicit_config_required");
    const auto config = fio::text(dir.path()/fio::path("open.conf"));
    testFiles::File::create(fio::path(config),"[test]\ntype = local\n");
#ifdef _WIN32
    auto acl=ii::process::Process::start({.arguments={"icacls.exe",config,"/grant","*S-1-1-0:(R)"}});
    CTEST_CHECK(acl);auto reply=acl->communicate();CTEST_CHECK(reply && reply->exit.code==0);
#else
    std::filesystem::permissions(fio::path(config),std::filesystem::perms::owner_all|std::filesystem::perms::group_read);
#endif
    StorageBridge unsafe({executable, config, {}, fio::text(dir.path())}, events);
    CTEST_COMPARE(run(unsafe, {StorageOperation::Providers}).error, "private_config_required");
}
void StorageBridgeTests::serverRequiresAuthentication() {
    const auto executable = std::string(std::getenv("IIWEBSERVER_TEST_RCLONE")?std::getenv("IIWEBSERVER_TEST_RCLONE"):"");
    if (executable.empty()) throw web_test::Skip("Set IIWEBSERVER_TEST_RCLONE");
    testFiles::TemporaryDirectory dir(fio::path(testDirectory()));
    CTEST_CHECK(createDir(fio::text(dir.path()/"files")));
    FileProtocolServer server({executable, {}, {}, fio::text(dir.path())}, events);
    FileServerOptions options;
    options.root = fio::text(dir.path()/fio::path("files")); options.port = 19876; options.protocol = FileServerProtocol::WebDav;
    CTEST_CHECK(!server.start(options)); CTEST_COMPARE(server.errorString(), "authentication_required");
    options.username = "account"; options.password = "password"; options.address = Address::any();
    CTEST_CHECK(!server.start(options)); CTEST_COMPARE(server.errorString(), "cleartext_disabled");
    options.protocol = FileServerProtocol::WebDavs;
    CTEST_CHECK(!server.start(options)); CTEST_COMPARE(server.errorString(), "tls_identity_required");
    options.protocol = FileServerProtocol::Sftp;
    CTEST_CHECK(!server.start(options)); CTEST_COMPARE(server.errorString(), "ssh_host_key_required");
#ifdef _WIN32
    options.protocol = FileServerProtocol::Nfs;
    CTEST_CHECK(!server.start(options)); CTEST_COMPARE(server.errorString(), "unsupported_protocol");
#endif
    CTEST_CHECK(!server.isRunning());
}
int main(int argc, char** argv)
{
    web_test::CTestRunner runner;
    StorageBridgeTests tests;
    runner.run("actualCatalogueAndFileOperations", [&] { tests.actualCatalogueAndFileOperations(); });
    runner.run("rejectUnsafeConfiguration", [&] { tests.rejectUnsafeConfiguration(); });
    runner.run("serverRequiresAuthentication", [&] { tests.serverRequiresAuthentication(); });
    return runner.result();
}
