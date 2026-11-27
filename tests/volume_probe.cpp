#include <iiWebServer>
#include "CTestSupport.h"
#include "TestPaths.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>

using namespace iiWebServer;
namespace {
void capacityAndRootIdentity()
{
    const auto path = QDir::fromNativeSeparators(testDirectory()) + "/volume";
    CTEST_CHECK(QDir().mkpath(path));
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
    CTEST_CHECK(QDir().rmdir(path));
    const auto unavailable = probe.execute({path, bound.identity});
    CTEST_CHECK(!unavailable.connected); CTEST_CHECK(!unavailable.error.isEmpty());
    CTEST_CHECK(!probe.execute({"relative", std::nullopt}).connected);
}
void rejectsSymlinkRoot()
{
    const auto real = QDir::fromNativeSeparators(testDirectory()) + "/real";
    const auto link = QDir::fromNativeSeparators(testDirectory()) + "/link";
    CTEST_CHECK(QDir().mkpath(real));
    if (!QFile::link(real, link)) throw web_test::Skip("symbolic link creation unavailable");
    if (!QFileInfo(link).isSymLink()) throw web_test::Skip("native symbolic link unavailable");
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
