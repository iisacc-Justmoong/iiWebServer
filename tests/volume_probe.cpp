#include <filesystem>
#include <iiWebServer>
#include "CTestSupport.h"
#include "TestPaths.h"

using namespace iiWebServer;
namespace {
void capacityAndRootIdentity()
{
    const auto path = testDirectory() + "/volume";
    CTEST_CHECK(createDir(path));
    const VolumeProbe probe;
    const auto bound = probe.execute({path, std::nullopt});
    CTEST_CHECK(bound.connected);
    CTEST_CHECK(bound.totalBytes > 0);
    CTEST_CHECK(bound.availableBytes <= bound.totalBytes);
    const auto monitored = probe.execute({path, bound.identity});
    CTEST_CHECK(monitored.connected);
    CTEST_CHECK(monitored.identity.device == bound.identity.device);
    CTEST_CHECK(monitored.identity.file == bound.identity.file);
    auto wrong = bound.identity; ++wrong.file;
    const auto replaced = probe.execute({path, wrong});
    CTEST_CHECK(!replaced.connected); CTEST_CHECK(replaced.error == "root_changed");
    CTEST_CHECK(std::filesystem::remove(fio::path(path)));
    const auto unavailable = probe.execute({path, bound.identity});
    CTEST_CHECK(!unavailable.connected); CTEST_CHECK(!unavailable.error.empty());
    CTEST_CHECK(!probe.execute({"relative", std::nullopt}).connected);
}
void rejectsSymlinkRoot()
{
    const auto real = testDirectory() + "/real";
    const auto link = testDirectory() + "/link";
    CTEST_CHECK(createDir(real));
    if (!createLink(real, link)) throw web_test::Skip("symbolic link creation unavailable");
    if (!std::filesystem::is_symlink(fio::path(link))) throw web_test::Skip("native symbolic link unavailable");
    CTEST_CHECK(!VolumeProbe{}.execute({link, std::nullopt}).connected);
}
}
int main()
{
    web_test::CTestRunner runner;
    runner.run("capacityAndRootIdentity", capacityAndRootIdentity);
    runner.run("rejectsSymlinkRoot", rejectsSymlinkRoot);
    return runner.result();
}
