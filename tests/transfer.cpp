#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <format>
#include <iiSDKCore/Core/Text/Uri.h>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "CTestSupport.h"
#include "EventWait.h"
#include "SignalRecorder.h"
#include "TestPaths.h"
#include "NetworkFixture.h"
#include "Transfer.h"

using namespace iiWebServer;

class TransferTests final {
    ii::runtime::EventLoop events{8192};
    ii::runtime::CallbackScope callbacks{events};
public:
    // Reject two requests before any transport is opened. A receiver that
    // throws while handling the first must not stop the second notification.
    void failedReceiverDoesNotStopTransfers() {
        FileTransfer transfer(events);
        std::vector<std::string> delivered;
        transfer.finished.subscribe(transfer.callbacks, [&](const std::string &id, const TransferResult &result) {
            if (!result.ok && !result.error.empty()) delivered.push_back(id);
            if (delivered.size() == 1) throw 13;
        });
        const auto first = transfer.start({});
        const auto second = transfer.start({});
        try { events.poll(); }
        catch (...) { throw std::runtime_error("transfer receiver escaped its event"); }
        CTEST_COMPARE(delivered, (std::vector<std::string>{first, second}));
        CTEST_COMPARE(transfer.activeCount(), 0);
        CTEST_COMPARE(transfer.callbackFailureCount(), std::uint64_t(1));
    }
    void binaryRoundTripAndIntegrity();
    void failedDownloadPreservesDestination();
    void policyRejectsBeforeIO();
    void httpErrorsRedirectsAndCancellation();
};

static bool writeFile(const std::string &path, const std::string &bytes) {
    testFiles::File::write(fio::path(path),bytes);return true;
}
static std::string readFile(const std::string &path) {
    return testFiles::File::read(fio::path(path));
}
static TransferResult waitResult(FileTransfer &transfer, const TransferRequest &request) {
    web_test::SignalRecorder spy(&transfer, &FileTransfer::finished);
    const auto id = transfer.start(request);
    if (spy.empty()) spy.wait(10000);
    if (spy.size() != 1 || std::get<0>(spy[0]) != id) return {false, false, "test_timeout"};
    return std::get<1>(spy[0]);
}

void TransferTests::binaryRoundTripAndIntegrity() {
    if (FileTransfer::backendVersion().empty()) throw web_test::Skip("libcurl disabled");
    testFiles::TemporaryDirectory dir(fio::path(testDirectory()));
    CTEST_CHECK(dir.isValid());
    std::string bytes(3 * 1024 * 1024 + 123, '\0');
    for (std::ptrdiff_t i = 0; i < bytes.size(); ++i) bytes[i] = char(i % 256);
    CTEST_CHECK(writeFile(fio::text(dir.path()/fio::path("소스 model.bin")), bytes));
    FileTransfer transfer(events);
    TransferRequest request;
    request.url = fileUrl(fio::text(dir.path()/fio::path("소스 model.bin")));
    request.localPath = fio::text(dir.path()/fio::path("out.any-extension"));
    request.expectedSha256 = iiFileProvider::native::sha256(bytes);
    auto result = waitResult(transfer, request);
    CTEST_CHECK_MESSAGE(result.ok, result.error.c_str());
    CTEST_COMPARE(result.bytes, bytes.size());
    CTEST_COMPARE(result.sha256, request.expectedSha256);
    CTEST_COMPARE(readFile(request.localPath), bytes);
    request.operation = TransferOperation::Upload;
    request.url = fileUrl(fio::text(dir.path()/fio::path("uploaded")));
    result = waitResult(transfer, request);
    CTEST_CHECK_MESSAGE(result.ok, result.error.c_str());
    CTEST_COMPARE(readFile(fio::text(dir.path()/"uploaded")), bytes);
    CTEST_COMPARE(transfer.activeCount(), 0);
    // Zero-byte files are still files and must not be treated as failed reads.
    CTEST_CHECK(writeFile(fio::text(dir.path()/fio::path("empty")), {}));
    request.operation = TransferOperation::Download;
    request.url = fileUrl(fio::text(dir.path()/fio::path("empty")));
    request.expectedSha256 = iiFileProvider::native::sha256(std::string());
    result = waitResult(transfer, request);
    CTEST_CHECK_MESSAGE(result.ok, result.error.c_str());
    CTEST_COMPARE(result.bytes, 0);
    CTEST_COMPARE(readFile(request.localPath), std::string());
}

void TransferTests::failedDownloadPreservesDestination() {
    if (FileTransfer::backendVersion().empty()) throw web_test::Skip("libcurl disabled");
    testFiles::TemporaryDirectory dir(fio::path(testDirectory()));
    CTEST_CHECK(writeFile(fio::text(dir.path()/fio::path("source")), std::string(400000, 'x')));
    const auto destination = fio::text(dir.path()/fio::path("destination"));
    CTEST_CHECK(writeFile(destination, "keep"));
    FileTransfer transfer(events);
    TransferRequest request;
    request.url = fileUrl(fio::text(dir.path()/fio::path("source")));
    request.localPath = destination;
    request.expectedSha256 = std::string(64, '0');
    const auto result = waitResult(transfer, request);
    CTEST_CHECK_MESSAGE(result.error == "checksum_mismatch",result.error.c_str());
    CTEST_COMPARE(readFile(destination), "keep");
    request.expectedSha256.clear();
    request.maximumBytes = 1024;
    CTEST_CHECK(!waitResult(transfer, request).ok);
    CTEST_COMPARE(readFile(destination), "keep");
}

void TransferTests::policyRejectsBeforeIO() {
    FileTransfer transfer(events);
    if (FileTransfer::backendVersion().empty()) {
        CTEST_COMPARE(waitResult(transfer, {}).error, "backend_unavailable");
        CTEST_CHECK(FileTransfer::protocols().empty());
        return;
    }
    TransferRequest r;
    r.url = std::string("http://example.com/file");
    r.localPath = "/nonexistent/destination";
    CTEST_COMPARE(waitResult(transfer, r).error, "cleartext_disabled");
    r.url = std::string("https://user:secret@example.com/file");
    CTEST_COMPARE(waitResult(transfer, r).error, "invalid_url");
    r.url = std::string("telnet://example.com/");
    CTEST_COMPARE(waitResult(transfer, r).error, "unsupported_protocol");
    r.url = std::string("https://example.com/file");
    r.httpVersion = "invalid";
    CTEST_COMPARE(waitResult(transfer, r).error, "unsupported_http_version");
    r.httpVersion.clear();
    r.expectedSha256 = "invalid";
    CTEST_COMPARE(waitResult(transfer, r).error, "invalid_checksum");
    for (const auto &p : FileTransfer::protocols()) {
        CTEST_CHECK(p.download || p.upload);
        if (p.scheme == "sftp") {
            r.expectedSha256.clear();
            r.url = std::string("sftp://example.com/file");
            CTEST_COMPARE(waitResult(transfer, r).error, "ssh_known_hosts_required");
        }
    }
}

void TransferTests::httpErrorsRedirectsAndCancellation() {
    if (FileTransfer::backendVersion().empty()) throw web_test::Skip("libcurl disabled");
    TestTcpServer server(events);
    CTEST_CHECK(server.listen(Address::loopback()));
    int requests = 0;
    server.newConnection.subscribe(callbacks, [&] {
        auto *socket = server.nextPendingConnection();

        socket->readyRead.subscribe(socket->callbacks, [socket, &requests] {
            const auto data = socket->readAll();
            if (!data.contains("\r\n\r\n")) return;
            ++requests;
            if (data.starts_with("GET /slow")) return;
            if (data.starts_with("GET /redirect"))
                socket->write("HTTP/1.1 302 Found\r\nLocation: file:///etc/passwd\r\nContent-Length: 0\r\n\r\n");
            else socket->write("HTTP/1.1 404 Not Found\r\nContent-Length: 6\r\n\r\nsecret");
            socket->disconnectFromHost();
        });
    });
    testFiles::TemporaryDirectory dir(fio::path(testDirectory()));
    FileTransfer transfer(events);
    TransferRequest r;
    r.url = std::string(std::format("http://127.0.0.1:{}/missing",server.serverPort()));
    r.localPath = fio::text(dir.path()/fio::path("old"));
    CTEST_CHECK(writeFile(r.localPath, "old"));
    const auto missing = waitResult(transfer, r);
    CTEST_COMPARE(missing.responseCode, 404);
    CTEST_CHECK(!missing.ok);
    CTEST_COMPARE(readFile(r.localPath), "old");
    r.url = ii::core::parse_uri(r.url)->origin()+"/redirect";
    CTEST_COMPARE(waitResult(transfer, r).error, "redirect_requires_new_request");
    CTEST_COMPARE(readFile(r.localPath), "old");
    CTEST_COMPARE(requests, 2);
    r.url = ii::core::parse_uri(r.url)->origin()+"/slow";
    web_test::SignalRecorder spy(&transfer, &FileTransfer::finished);
    auto id = transfer.start(r);
    CTEST_WAIT_COMPARE_TIMEOUT(requests, 3, 5000);
    transfer.cancel(id);
    CTEST_WAIT_COMPARE_TIMEOUT(spy.size(), 1, 3000);
    CTEST_CHECK(std::get<1>(spy[0]).cancelled);
    CTEST_COMPARE(readFile(r.localPath), "old");
    CTEST_COMPARE(transfer.activeCount(), 0);
}

int main(int argc, char** argv)
{
    if (argc > 2) {
        std::cerr << "Expected a case name or --offline" << std::endl;
        return 1;
    }
    const std::string_view selection = argc == 2 ? argv[1] : "";
    const bool offline = selection == "--offline";
    web_test::CTestRunner runner(offline ? std::string_view{} : selection);
    TransferTests tests;
    runner.run("failedReceiverDoesNotStopTransfers", [&] { tests.failedReceiverDoesNotStopTransfers(); });
    runner.run("binaryRoundTripAndIntegrity", [&] { tests.binaryRoundTripAndIntegrity(); });
    runner.run("failedDownloadPreservesDestination", [&] { tests.failedDownloadPreservesDestination(); });
    if (!offline)
        runner.run("policyRejectsBeforeIO", [&] { tests.policyRejectsBeforeIO(); });
    if (!offline)
        runner.run("httpErrorsRedirectsAndCancellation", [&] { tests.httpErrorsRedirectsAndCancellation(); });
    return runner.result();
}
