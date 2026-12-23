#include "CTestSupport.h"
#include "QtEventWait.h"
#include "TestPaths.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QProcess>
#include <QTemporaryDir>
#include <iiWebServer.h>

// Run a real diagnostic client against an isolated account relay and host.
// The intentionally slow handler exercises a request already sent to the
// host; its delay must not be mistaken for a failure to discover that host.
static void delayedResponseReachesTheDiagnosticClient(const QString &executable)
{
    using namespace iiWebServer;
    RelayServer relay([](const QByteArray &credential, AuthCompletion done) {
        done({credential == "alice" ? QStringLiteral("alice") : QString(),
              QDateTime::currentDateTimeUtc().addSecs(60)});
    });
    CTEST_CHECK(relay.listen(Address::loopback()));

    PeerOptions options;
    options.relayUrl = QUrl(QStringLiteral("ws://127.0.0.1:%1").arg(relay.port()));
    options.credential = "alice";
    options.peerId = "slow-host";
    options.name = "slow-host";
    options.localEnabled = false;
    Peer host;
    int requests = 0;
    CTEST_CHECK(host.start(options, [&](const auto &, const auto &) {
        ++requests;
        web_test::processFor(9000);
        return QJsonObject{{"ok", true}, {"value", "delayed"}};
    }));
    CTEST_WAIT_DEFAULT(host.isReady());

    QTemporaryDir work(testDirectory() + QStringLiteral("/cli-deadline-XXXXXX"));
    CTEST_CHECK(work.isValid());
    QFile credential(work.filePath(QStringLiteral("credential")));
    CTEST_CHECK(credential.open(QIODevice::WriteOnly));
    CTEST_COMPARE(credential.write("alice"), qint64(5));
    credential.close();

    QProcess client;
    client.start(executable, {"--relay", options.relayUrl.toString(), "--credential-file", credential.fileName(),
                              "--id", "slow-client", "--peer", "slow-host", "--no-local"});
    CTEST_CHECK(client.waitForStarted(5000));
    CTEST_WAIT_VERIFY(client.state() == QProcess::NotRunning, 25000);
    const auto output = client.readAllStandardOutput();
    const auto error = client.readAllStandardError();
    const auto details = QString::fromUtf8(output + error).toUtf8();
    CTEST_CHECK_MESSAGE(client.exitStatus() == QProcess::NormalExit && client.exitCode() == 0, details.constData());
    const auto response = QJsonDocument::fromJson(output).object();
    CTEST_COMPARE(response.value("transport").toString(), QStringLiteral("remote"));
    CTEST_CHECK(response.value("result").toObject().value("ok").toBool());
    CTEST_COMPARE(response.value("result").toObject().value("value").toString(), QStringLiteral("delayed"));
    CTEST_COMPARE(requests, 1);
}

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    if (argc != 2) return 1;
    web_test::CTestRunner runner;
    runner.run("delayedResponseReachesTheDiagnosticClient", [&] {
        delayedResponseReachesTheDiagnosticClient(QString::fromLocal8Bit(argv[1]));
    });
    return runner.result();
}
