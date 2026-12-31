#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <regex>
#include <iiSDKCore/Runtime/Callbacks.h>
#include <iiFileProviderNativeDevice.h>
#include <FileOperations.h>
#include <iiSDKCore/Core/Text/Uri.h>
#include <chrono>
#include <random>
#include <thread>
#include <stdexcept>
#include <openssl/evp.h>
#include "Transfer.h"
#include "NetworkTypes.h"
#include <atomic>
#include <algorithm>
#include <functional>
#include <limits>
#ifdef IIWEBSERVER_CURL
#include <curl/curl.h>
#endif

namespace iiWebServer {
namespace {
struct Job {
    std::atomic_bool cancelled{false};
    ii::runtime::TaskToken terminal;
    TransferResult result;
    // The dispatch thread owns the slot. Join before freeing the input,
    // output and callback token borrowed by the transfer worker.
    std::jthread worker;
    ~Job() { cancelled = true; if (worker.joinable()) worker.join(); terminal.cancel(); }
};

#ifdef IIWEBSERVER_CURL
bool curlReady() {
    // One initialization per library lifetime, before any transfer threads start.
    static const auto status = curl_global_init(CURL_GLOBAL_DEFAULT);
    return status == CURLE_OK;
}
std::string wireScheme(std::string scheme) {
    if (scheme == "webdav") return "http";
    if (scheme == "webdavs") return "https";
    if (scheme == "ftpes") return "ftp";
    return scheme;
}
bool upload(const TransferRequest &r) { return r.operation == TransferOperation::Upload; }

std::string validate(const TransferRequest &r) {
    if (r.operation != TransferOperation::Download && r.operation != TransferOperation::Upload && r.operation != TransferOperation::List)
        return "unsupported_operation";
    if (r.url.size() > 16384) return "invalid_url";
    const auto target = ii::core::parse_uri(r.url);
    if (!target || target->fragment) return "invalid_url";
    const auto& scheme = target->scheme;
    if (!r.httpVersion.empty() && (!std::ranges::contains(FileTransfer::httpVersions(),r.httpVersion)
        || (wireScheme(scheme) != "http" && wireScheme(scheme) != "https"))) return "unsupported_http_version";
    if (r.httpVersion == "3" && wireScheme(scheme) != "https") return "unsupported_http_version";
    const auto protocols = FileTransfer::protocols();
    const auto p = std::find_if(protocols.begin(), protocols.end(), [&](const auto &p) { return p.scheme == scheme; });
    if (p == protocols.end()) return "unsupported_protocol";
    if ((upload(r) && !p->upload) || (r.operation == TransferOperation::List && !p->list)) return "unsupported_operation";
    if (scheme == "file") {
        if (!target->host.empty() || target->query || !target->path.starts_with('/')) return "invalid_url";
    } else {
        if (target->host.empty()) return "invalid_url";
        if (!p->encrypted && !r.allowCleartext && !(Address::parse(target->host) && Address::parse(target->host)->is_loopback())) return "cleartext_disabled";
    }
    if (!r.expectedSha256.empty() && !std::regex_search(std::string(r.expectedSha256), std::regex("^[a-fA-F0-9]{64}$")))
        return "invalid_checksum";
    if (r.timeoutMs <= 0 || r.connectTimeoutMs <= 0 || r.maximumBytes < 0) return "invalid_limits";
    if ((scheme == "sftp" || scheme == "scp") && (r.sshKnownHosts.contains('\0')
        || !iiFileProvider::fsio::path(r.sshKnownHosts).is_absolute()
        || !iiFileProvider::fsio::ordinary(iiFileProvider::fsio::path(r.sshKnownHosts)))) return "ssh_known_hosts_required";
    if (r.localPath.contains('\0') || !iiFileProvider::fsio::path(r.localPath).is_absolute()) return "invalid_local_path";
    if (r.username.contains('\0') || r.password.contains('\0') || r.keyPassword.contains('\0')
        || r.bearerToken.contains('\0') || r.bearerToken.contains('\r') || r.bearerToken.contains('\n')) return "invalid_credentials";
    if ((!r.bearerToken.empty() || !r.awsSigV4.empty()) && wireScheme(scheme) != "https" && wireScheme(scheme) != "http")
        return "unsupported_authentication";
    if (!r.awsSigV4.empty() && (!r.bearerToken.empty()
        || !std::regex_search(r.awsSigV4, std::regex("^[A-Za-z0-9_-]+:[A-Za-z0-9_-]+:[A-Za-z0-9_-]+:[A-Za-z0-9_-]+$"))))
        return "invalid_authentication";
    return {};
}

struct IO {
    iiFileProvider::native::Device *input = nullptr;
    iiFileProvider::native::Device *output = nullptr;
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> hash{EVP_MD_CTX_new(),EVP_MD_CTX_free};
    Job *job = nullptr;
    std::int64_t bytes = 0;
    std::int64_t maximum = 0;
    std::string error;
    bool uploading = false;
    std::chrono::steady_clock::time_point lastProgress;
    std::function<void(std::int64_t, std::int64_t)> progress;
};
// libcurl's C frames must never be unwound. Each adapter returns the
// documented abort sentinel, leaving the uncommitted destination untouched.
size_t writeData(char *data, size_t size, size_t count, void *opaque) noexcept try {
    auto &io = *static_cast<IO *>(opaque);
    if (size && count > size_t(std::numeric_limits<std::int64_t>::max()) / size) return 0;
    const auto n = std::int64_t(size * count);
    if (io.uploading) return size * count; // Do not retain a server's upload response body.
    if (io.job->cancelled) return 0;
    if (n > std::numeric_limits<std::int64_t>::max() - io.bytes || (io.maximum && n > io.maximum - io.bytes)) {
        io.error = "size_limit_exceeded";
        return 0;
    }
    if (io.output->write(data, n) != n) { io.error = "local_write_failed"; return 0; }
    if (EVP_DigestUpdate(io.hash.get(), data, n) != 1) throw std::runtime_error("Digest update failed");
    io.bytes += n;
    return size * count;
} catch (...) {
    static_cast<IO *>(opaque)->error = std::string("local_write_failed");
    return 0;
}
size_t readData(char *data, size_t size, size_t count, void *opaque) noexcept try {
    auto &io = *static_cast<IO *>(opaque);
    if (io.job->cancelled || (size && count > size_t(std::numeric_limits<std::int64_t>::max()) / size)) return CURL_READFUNC_ABORT;
    const auto n = io.input->read(data, std::int64_t(size * count));
    if (n < 0) { io.error = "local_read_failed"; return CURL_READFUNC_ABORT; }
    if (EVP_DigestUpdate(io.hash.get(), data, n) != 1) throw std::runtime_error("Digest update failed");
    io.bytes += n;
    return size_t(n);
} catch (...) {
    static_cast<IO *>(opaque)->error = std::string("local_read_failed");
    return CURL_READFUNC_ABORT;
}
int seekData(void *opaque, curl_off_t offset, int origin) noexcept try {
    auto &io = *static_cast<IO *>(opaque);
    if (offset != 0 || origin != SEEK_SET || !io.input->seek(0)) return CURL_SEEKFUNC_CANTSEEK;
    if (EVP_DigestInit_ex(io.hash.get(),EVP_sha256(),nullptr)!=1) return CURL_SEEKFUNC_FAIL; io.bytes = 0;
    return CURL_SEEKFUNC_OK;
} catch (...) {
    static_cast<IO *>(opaque)->error = std::string("local_read_failed");
    return CURL_SEEKFUNC_FAIL;
}
int progressData(void *opaque, curl_off_t dlTotal, curl_off_t dlNow, curl_off_t ulTotal, curl_off_t ulNow) noexcept try {
    auto &io = *static_cast<IO *>(opaque);
    if (io.job->cancelled) return 1;
    const auto total = io.uploading ? ulTotal : dlTotal;
    if (io.maximum && total > io.maximum) { io.error = "size_limit_exceeded"; return 1; }
    if (std::chrono::steady_clock::now() - io.lastProgress >= std::chrono::milliseconds(100)) {
        // Progress is advisory. Failure to enqueue it does not corrupt any
        // bytes and must not abort an otherwise valid transfer.
        try { io.progress(io.uploading ? ulNow : dlNow, total); }
        catch (...) { /* The terminal notification still carries the byte count. */ }
        io.lastProgress = std::chrono::steady_clock::now();
    }
    return 0;
} catch (...) {
    static_cast<IO *>(opaque)->error = std::string("transfer_failed");
    return 1;
}

TransferResult perform(const TransferRequest &r, Job &job, std::function<void(std::int64_t, std::int64_t)> progress) {
    TransferResult result;
    result.protocol = ii::core::parse_uri(r.url)->scheme;
    const auto local = iiFileProvider::fsio::path(r.localPath);
    iiFileProvider::native::Device input(false);
    iiFileProvider::native::AtomicSave output;
    IO io;
    io.input = &input;
    io.job = &job;
    io.uploading = upload(r);
    io.maximum = r.maximumBytes;
    io.progress = std::move(progress);
    io.lastProgress = std::chrono::steady_clock::now();
    if (!io.hash || EVP_DigestInit_ex(io.hash.get(),EVP_sha256(),nullptr)!=1) {
        result.error = "backend_initialization_failed"; return result;
    }
    try {
        if (io.uploading) {
            if (!iiFileProvider::fsio::ordinary(local)) { result.error = "local_read_failed"; return result; }
            input.open(local,{.read=true,.noFollow=true});
            if (r.maximumBytes && input.size() > r.maximumBytes) { result.error = "size_limit_exceeded"; return result; }
            if (!r.expectedSha256.empty()) {
                // Validate before any upload bytes are exposed. Rewind the
                // same descriptor and hash the actual transmitted bytes too.
                std::string block(512*1024,0);
                while (!job.cancelled) {
                    const auto count = input.read(block.data(), block.size());
                    if (!count) break;
                    if (count<0 || EVP_DigestUpdate(io.hash.get(),block.data(),count)!=1) {
                        result.error="local_read_failed"; return result;
                    }
                }
                if (job.cancelled) { result.cancelled=true; result.error="cancelled"; return result; }
                std::string digest(32,0);
                if (EVP_DigestFinal_ex(io.hash.get(), reinterpret_cast<unsigned char*>(digest.data()), nullptr)!=1
                    || ii::core::encode_hex(digest)!=ii::core::ascii_lower(r.expectedSha256)) {
                    result.error="checksum_mismatch"; return result;
                }
                if (!input.seek(0) || EVP_DigestInit_ex(io.hash.get(),EVP_sha256(),nullptr)!=1) {
                    result.error="local_read_failed"; return result;
                }
            }
        } else { output.open(local); io.output=&output.device(); }
    } catch (const iiFileProvider::native::FileError&) {
        result.error=io.uploading?"local_read_failed":"local_write_failed"; return result;
    }

    auto *easy = curl_easy_init();
    auto *multi = curl_multi_init();
    if (!easy || !multi) {
        if (easy) curl_easy_cleanup(easy);
        if (multi) curl_multi_cleanup(multi);
        result.error = "backend_initialization_failed"; return result;
    }
    curl_slist *headers = nullptr;
    // Also release partially initialized handles when an option conversion
    // or a local operation throws. IO remains alive until cleanup returns.
    struct Cleanup final {
        CURL *easy;
        CURLM *multi;
        curl_slist *&headers;
        ~Cleanup() {
        curl_easy_cleanup(easy);
        curl_multi_cleanup(multi);
        curl_slist_free_all(headers);
        }
    } release{easy,multi,headers};
    const auto addHeader = [&](const char *value) {
        if (auto *appended = curl_slist_append(headers, value)) headers = appended;
        else return false;
        return true;
    };
    CURLcode setup = CURLE_OK;
    auto option = [&](CURLoption name, auto value) {
        const auto code = curl_easy_setopt(easy, name, value);
        if (setup == CURLE_OK) setup = code;
    };
    const auto wire = wireScheme(result.protocol);
    const auto url = wire + r.url.substr(r.url.find(':'));
    option(CURLOPT_URL,url.c_str());
    option(CURLOPT_PROTOCOLS_STR,wire.c_str());
    option(CURLOPT_FOLLOWLOCATION, 0L); // Each new endpoint needs a separate caller decision.
    option(CURLOPT_NETRC, long(CURL_NETRC_IGNORED));
    option(CURLOPT_PROXY, ""); // Do not inherit ambient credentials/proxy configuration.
    option(CURLOPT_NOSIGNAL, 1L);
    option(CURLOPT_SSL_VERIFYPEER, 1L);
    option(CURLOPT_SSL_VERIFYHOST, 2L);
    option(CURLOPT_SSLVERSION, long(CURL_SSLVERSION_TLSv1_2));
    option(CURLOPT_CONNECTTIMEOUT_MS, long(r.connectTimeoutMs));
    option(CURLOPT_TIMEOUT_MS, long(r.timeoutMs));
    option(CURLOPT_FAILONERROR, 1L);
    if (r.httpVersion == "1.0") option(CURLOPT_HTTP_VERSION, long(CURL_HTTP_VERSION_1_0));
    else if (r.httpVersion == "1.1") option(CURLOPT_HTTP_VERSION, long(CURL_HTTP_VERSION_1_1));
    else if (r.httpVersion == "2") option(CURLOPT_HTTP_VERSION, long(CURL_HTTP_VERSION_2_0));
    else if (r.httpVersion == "3") option(CURLOPT_HTTP_VERSION, long(CURL_HTTP_VERSION_3));
    option(CURLOPT_WRITEFUNCTION, &writeData);
    option(CURLOPT_WRITEDATA, &io);
    option(CURLOPT_XFERINFOFUNCTION, &progressData);
    option(CURLOPT_XFERINFODATA, &io);
    option(CURLOPT_NOPROGRESS, 0L);
    if (r.maximumBytes) option(CURLOPT_MAXFILESIZE_LARGE, curl_off_t(r.maximumBytes));
    if (!r.username.empty()) option(CURLOPT_USERNAME, r.username.data());
    if (!r.password.empty()) option(CURLOPT_PASSWORD, r.password.data());
    if (!r.caFile.empty()) option(CURLOPT_CAINFO, r.caFile.data());
    if (!r.clientCertificate.empty()) option(CURLOPT_SSLCERT, r.clientCertificate.data());
    if (!r.clientKey.empty()) option(CURLOPT_SSLKEY, r.clientKey.data());
    if (!r.keyPassword.empty()) option(CURLOPT_KEYPASSWD, r.keyPassword.data());
    if (!r.sshKnownHosts.empty()) option(CURLOPT_SSH_KNOWNHOSTS, r.sshKnownHosts.data());
    if (!r.sshPrivateKey.empty()) option(CURLOPT_SSH_PRIVATE_KEYFILE, r.sshPrivateKey.data());
    if (!r.sshPublicKey.empty()) option(CURLOPT_SSH_PUBLIC_KEYFILE, r.sshPublicKey.data());
    if (!r.awsSigV4.empty()) option(CURLOPT_AWS_SIGV4, r.awsSigV4.data());
    if (result.protocol == "ftpes" || result.protocol == "ftps") option(CURLOPT_USE_SSL, long(CURLUSESSL_ALL));
    if (!r.bearerToken.empty() && !addHeader(("Authorization: Bearer " + r.bearerToken).data())) {
        result.error = "backend_initialization_failed"; return result;
    }
    if (io.uploading) {
        option(CURLOPT_UPLOAD, 1L);
        option(CURLOPT_READFUNCTION, &readData);
        option(CURLOPT_READDATA, &io);
        option(CURLOPT_SEEKFUNCTION, &seekData);
        option(CURLOPT_SEEKDATA, &io);
        option(CURLOPT_INFILESIZE_LARGE, curl_off_t(input.size()));
    } else if (r.operation == TransferOperation::List) {
        if (result.protocol.starts_with("webdav")) {
            option(CURLOPT_CUSTOMREQUEST, "PROPFIND");
            if (!addHeader("Depth: 1")) { result.error = "backend_initialization_failed"; return result; }
        } else option(CURLOPT_DIRLISTONLY, 1L);
    }
    if (headers) option(CURLOPT_HTTPHEADER, headers);
    CURLcode code = setup;
    if (setup == CURLE_OK && curl_multi_add_handle(multi, easy) == CURLM_OK) {
        int running = 1;
        CURLMcode mc = CURLM_OK;
        while (running && !job.cancelled) {
            mc = curl_multi_perform(multi, &running);
            if (mc != CURLM_OK || !running) break;
            mc = curl_multi_poll(multi, nullptr, 0, 100, nullptr);
            if (mc != CURLM_OK) break;
        }
        code = CURLE_FAILED_INIT;
        int queued = 0;
        while (auto *message = curl_multi_info_read(multi, &queued))
            if (message->msg == CURLMSG_DONE) code = message->data.result;
        if (job.cancelled) code = CURLE_ABORTED_BY_CALLBACK;
        curl_multi_remove_handle(multi, easy);
    } else if (code == CURLE_OK) code = CURLE_FAILED_INIT;
    long response = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &response);
    result.responseCode = int(response);
    long httpVersion = 0;
    curl_easy_getinfo(easy, CURLINFO_HTTP_VERSION, &httpVersion);
    if (httpVersion == CURL_HTTP_VERSION_1_0) result.httpVersion = "1.0";
    else if (httpVersion == CURL_HTTP_VERSION_1_1) result.httpVersion = "1.1";
    else if (httpVersion == CURL_HTTP_VERSION_2_0) result.httpVersion = "2";
    else if (httpVersion == CURL_HTTP_VERSION_3) result.httpVersion = "3";
    result.bytes = io.bytes;
    std::string digest(32,0);
    if (EVP_DigestFinal_ex(io.hash.get(), reinterpret_cast<unsigned char*>(digest.data()),nullptr)!=1)
        io.error = "transfer_failed";
    result.sha256 = ii::core::encode_hex(digest);
    result.cancelled = job.cancelled;
    if (result.cancelled) result.error = "cancelled";
    else if (!io.error.empty()) result.error = io.error;
    else if (code == CURLE_FILESIZE_EXCEEDED) result.error = "size_limit_exceeded";
    else if (code == CURLE_OPERATION_TIMEDOUT) result.error = "timeout";
    else if (code != CURLE_OK) result.error = "transfer_failed";
    else if ((wire == "http" || wire == "https") && response >= 300 && response < 400)
        result.error = "redirect_requires_new_request";
    else if (!r.expectedSha256.empty() && result.sha256 != ii::core::ascii_lower(r.expectedSha256)) result.error = "checksum_mismatch";
    else if (!io.uploading && !output.commit().succeeded) result.error = "local_commit_failed";
    else result.ok = true;
    return result;
}
#endif
} // namespace

struct FileTransfer::Impl final {
    std::map<std::string, std::unique_ptr<Job>> jobs;
    std::uint64_t callbackFailures = 0;
    template<class Publish>
    static void notify(FileTransfer *owner, Publish publish) noexcept {
        const ii::runtime::Observed<FileTransfer> guard(owner);
        try {
            const auto failures = publish();
            if (guard) guard->d->callbackFailures += failures;
        } catch (...) { if (guard) ++guard->d->callbackFailures; }
    }
};
FileTransfer::FileTransfer(ii::runtime::EventLoop& events) : callbacks(events), d(std::make_unique<Impl>()) {}
FileTransfer::~FileTransfer() {
    for (auto& [id, job] : d->jobs) job->cancelled = true;
    d->jobs.clear();
}
std::string FileTransfer::backendVersion() {
#ifdef IIWEBSERVER_CURL
    if (curlReady()) return std::string(curl_version());
#endif
    return {};
}
std::vector<std::string> FileTransfer::httpVersions() {
    std::vector<std::string> result;
#ifdef IIWEBSERVER_CURL
    if (!curlReady()) return result;
    bool http = false;
    for (const auto &p : protocols()) if (p.scheme == "http" || p.scheme == "https") http = true;
    if (!http) return result;
    result = {"1.0", "1.1"};
    const auto features = curl_version_info(CURLVERSION_NOW)->features;
    if (features & CURL_VERSION_HTTP2) result.push_back("2");
    if (features & CURL_VERSION_HTTP3) result.push_back("3");
#endif
    return result;
}
std::vector<TransferProtocol> FileTransfer::protocols() {
    std::vector<TransferProtocol> result;
#ifdef IIWEBSERVER_CURL
    if (!curlReady()) return result;
    const std::vector<TransferProtocol> candidates{
        {"file", true, true, false, false}, {"http", true, true, false, false},
        {"https", true, true, false, true}, {"webdav", true, true, true, false},
        {"webdavs", true, true, true, true}, {"ftp", true, true, true, false},
        {"ftps", true, true, true, true}, {"ftpes", true, true, true, true},
        {"sftp", true, true, true, true}, {"scp", true, true, false, true},
        {"tftp", true, true, false, false}, {"smb", true, true, false, false},
        {"smbs", true, true, false, true}, {"gopher", true, false, false, false},
        {"gophers", true, false, false, true}
    };
    const auto *version = curl_version_info(CURLVERSION_NOW);
    for (const auto &candidate : candidates) {
        for (const char *const *p = version->protocols; p && *p; ++p) {
            if (wireScheme(candidate.scheme) == std::string(*p)
                && (candidate.scheme != "ftpes" || (version->features & CURL_VERSION_SSL))) {
                result.push_back(candidate); break;
            }
        }
    }
#endif
    return result;
}
std::string FileTransfer::start(const TransferRequest &request) {
    std::random_device entropy;
    const auto id = ii::core::uuid_v4(entropy);
    std::string error;
#ifdef IIWEBSERVER_CURL
    error = curlReady() ? validate(request) : "backend_unavailable";
#else
    error = "backend_unavailable";
#endif
    if (error.empty() && d->jobs.size() >= 4) error = "too_many_transfers";
    if (!error.empty()) {
        TransferResult result; result.error = error;
        if (auto url=ii::core::parse_uri(request.url)) result.protocol = url->scheme;
        if (!callbacks.defer([this, id, result] {
            Impl::notify(this, [&] { return finished.publish(id, result); });
        })) return {};
        return id;
    }
#ifdef IIWEBSERVER_CURL
    // Reserve delivery before starting I/O. Progress can be coalesced or
    // dropped under load, while the final acknowledgement keeps its slot.
    auto admission = callbacks.events.on_signal([this,id] {
        auto job = d->jobs.extract(id);
        if (job.empty()) return;
        job.mapped()->worker.join();
        Impl::notify(this,[&] { return finished.publish(id,job.mapped()->result); });
    });
    if (!admission) return {};
    auto owned = std::make_unique<Job>();
    owned->terminal = admission.token;
    auto* job = owned.get();
    d->jobs.emplace(id,std::move(owned));
    const auto sender = callbacks.events.sender();
    const auto weak = callbacks.lifetime();
    try {
        job->worker = std::jthread([this,id,request,job,sender,weak] {
            try {
                job->result = perform(request,*job,[this,id,sender,weak](std::int64_t bytes,std::int64_t total){
                    (void)sender.post([this,id,bytes,total,weak] {
                        if (weak.expired() || !d->jobs.contains(id)) return;
                        Impl::notify(this,[&]{ return progress.publish(id,bytes,total); });
                    });
                });
            } catch (...) {
                job->result = {};
                job->result.cancelled = job->cancelled;
                job->result.error = job->result.cancelled ? "cancelled" : "transfer_failed";
            }
            sender.signal(job->terminal,ii::runtime::Clock::now());
        });
    } catch (...) {
        d->jobs.erase(id);
        return {};
    }
#endif
    return id;
}
void FileTransfer::cancel(const std::string &id) {
    if (const auto it=d->jobs.find(id);it!=d->jobs.end()) it->second->cancelled=true;
}
int FileTransfer::activeCount() const { return int(d->jobs.size()); }
std::uint64_t FileTransfer::callbackFailureCount() const noexcept { return d->callbackFailures; }
} // namespace iiWebServer
