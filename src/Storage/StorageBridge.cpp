#include <iiJson/Document.h>
#include <string>
#include <string_view>
#include <map>
#include <cstdint>
#include <regex>
#include <filesystem>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "StorageBridge.h"
#include <FileOperations.h>
#include <iiSDKCore/Process/Process.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <thread>
#include <chrono>
#include <random>
#include <cstdlib>
#include <vector>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#include <csignal>
#endif
#ifdef IIWEBSERVER_STORAGE_PROCESS
#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#undef CopyFile
#endif

namespace iiWebServer {
namespace {
namespace fs = std::filesystem;
namespace fio = iiFileProvider::fsio;
namespace proc = ii::process;
using namespace std::chrono_literals;

/// Do not pass raw backend diagnostics or inherited secret variables through
/// this interface. The absolute executable, working directory and credentials
/// are selected before handing the request to the owned worker.
bool regular(const std::string& path, bool execute = false) {
    if (path.empty() || path.contains('\0') || !ii::core::valid_utf8(path)) return false;
    const auto native=fio::path(path);
    std::error_code ec;
    if (!native.is_absolute() || !fs::is_regular_file(native,ec)) return false;
#ifdef _WIN32
    return ::_waccess(native.c_str(),4)==0 && (!execute || ii::core::ascii_lower(fio::text(native.extension()))==".exe");
#else
    return ::access(native.c_str(),execute?X_OK:R_OK)==0;
#endif
}

bool privatePath(const std::string &path,bool directory) {
    if (path.empty() || path.contains('\0') || !ii::core::valid_utf8(path)) return false;
    const auto nativePath=fio::path(path);
    std::error_code ec;
    if (!nativePath.is_absolute() || !fio::ordinary(nativePath,directory)
        || fs::canonical(nativePath,ec)!=nativePath.lexically_normal() || ec) return false;
#ifndef _WIN32
    const auto permissions=fs::status(nativePath,ec).permissions();
    const auto other=fs::perms::group_all|fs::perms::others_all;
    if (ec || (permissions&other)!=fs::perms::none || ::access(nativePath.c_str(),R_OK)!=0) return false;
#else
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    auto native = nativePath.wstring();
    if (GetNamedSecurityInfoW(native.data(), SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &descriptor) != ERROR_SUCCESS)
        return false;
    bool restricted = dacl != nullptr;
    for (const auto kind : {WinWorldSid, WinAuthenticatedUserSid, WinBuiltinUsersSid}) {
        BYTE sid[SECURITY_MAX_SID_SIZE]; DWORD size = sizeof(sid);
        TRUSTEE_W trustee{}; ACCESS_MASK rights = 0;
        if (!CreateWellKnownSid(kind, nullptr, sid, &size)) { restricted = false; break; }
        BuildTrusteeWithSidW(&trustee, sid);
        if (GetEffectiveRightsFromAclW(dacl, &trustee, &rights) != ERROR_SUCCESS
            || (rights & (FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE | WRITE_DAC | WRITE_OWNER))) {
            restricted = false; break;
        }
    }
    LocalFree(descriptor);
    if (!restricted) return false;
#endif
    return true;
}
std::string executable(const StorageBridgeOptions& o) {
    if (!o.executable.empty()) return regular(o.executable,true)?o.executable:std::string{};
    const auto env=proc::current_environment();
    if (!env || !env->contains("PATH")) return {};
#ifdef _WIN32
    constexpr auto separator=';';
    constexpr auto file="rclone.exe";
#else
    constexpr auto separator=':';
    constexpr auto file="rclone";
#endif
    for(const auto& entry:ii::core::split_fields(env->at("PATH"),separator,true)){
        const auto candidate=fio::text(fio::path(entry)/file);
        if(regular(candidate,true))return candidate;
    }
    return {};
}
std::string validateBackend(const StorageBridgeOptions &o, bool requireRclone = true) {
    if (requireRclone && executable(o).empty()) return "backend_unavailable";
    if (!privatePath(o.runtimeDirectory, true)) return "private_runtime_directory_required";
    if (!o.configFile.empty() && !privatePath(o.configFile, false)) return "private_config_required";
    if (o.configPassword.contains('\0')) return "invalid_config_password";
    return {};
}
bool remoteLocation(const std::string &path) { return path.starts_with(':') || !fio::path(path).is_absolute(); }
std::string validateLocation(const std::string &path, const StorageBridgeOptions &o) {
    if (path.empty() || path.size() > 8192 || path.contains('\0') || path.contains('\n') || path.contains('\r'))
        return "invalid_location";
    if (!remoteLocation(path)) return {};
    // Only a named remote, not rclone's on-the-fly :backend,option=value: syntax.
    if (!std::regex_search(path, std::regex("^[A-Za-z0-9_][A-Za-z0-9_-]*:[^\\x00-\\x1f]*$"))) return "invalid_location";
    if (o.configFile.empty()) return "explicit_config_required";
    return {};
}
proc::EnvironmentPatch environment(const StorageBridgeOptions& options) {
    proc::EnvironmentPatch result;
    if(auto env=proc::current_environment()){
        for(const auto* name:{"PATH","SystemRoot","WINDIR","LANG","LC_ALL"})
            if(auto it=env->find(name);it!=env->end())result[name]=it->second;
    }
    for(const auto* name:{"TMPDIR","TMP","TEMP","USERPROFILE","HOME"})result[name]=options.runtimeDirectory;
    result["PYTHONNOUSERSITE"]="1";
    if(!options.configPassword.empty()) result["RCLONE_CONFIG_PASS"]=options.configPassword;
    return result;
}
#ifdef _WIN32
constexpr auto emptyConfig="NUL";
#else
constexpr auto emptyConfig="/dev/null";
#endif
std::vector<std::string> commonArguments(const StorageBridgeOptions &o) {
    return {"--config", o.configFile.empty() ? emptyConfig : o.configFile,
            "--cache-dir", o.runtimeDirectory, "--use-json-log", "--log-level", "ERROR", "--stats", "0",
            "--ask-password=false", "--retries", "1", "--low-level-retries", "1"};
}
proc::Launch launchOptions(std::string program,std::vector<std::string> arguments,
                           const StorageBridgeOptions& options,proc::EnvironmentPatch environment,bool capture) {
    proc::Launch child;
    child.arguments=std::move(arguments);
    child.arguments.insert(child.arguments.begin(),std::move(program));
    child.working_directory=fio::path(options.runtimeDirectory);
    child.inherit_environment=false;
    child.environment=std::move(environment);
    child.input=proc::Input::closed;
    child.output=capture?proc::Output::pipe:proc::Output::discard;
    child.error=proc::ErrorOutput::discard;
    return child;
}

struct BridgeJob final {
    std::stop_source cancel;
    ii::runtime::TaskToken terminal;
    StorageResult result;
    std::jthread worker;
    ~BridgeJob() {
        cancel.request_stop();
        if(worker.joinable())worker.join();
        terminal.cancel();
    }
};

StorageResult runStorage(const proc::Launch& child, bool json, int timeoutMs,std::stop_source& cancellation) {
    StorageResult result;
    auto process=proc::Process::start(child);
    if(!process){result.error="backend_start_failed";return result;}
    constexpr std::size_t limit=16*1024*1024;
    std::size_t bytes=0;
    proc::CommunicationOptions options;
    options.deadline=ii::core::Deadline::after(std::chrono::milliseconds(timeoutMs));
    options.stop=cancellation.get_token();
    options.output_limit=limit;
    options.error_limit=0;
    options.polling_interval=10ms;
    options.receive=[&](proc::Stream stream,ii::core::ByteView block) {
        if(stream==proc::Stream::output && (bytes+=block.size())>limit)cancellation.request_stop();
    };
    auto reply=process->communicate({},options);
    if(bytes>limit || (reply && reply->output_truncated)) { result.error="result_size_limit_exceeded";return result; }
    if(!reply){result.error="backend_failed";return result;}
    result.exitCode=static_cast<int>(reply->exit.code);
    if(reply->exit.reason==proc::ExitReason::timed_out) result.error="timeout";
    else if(reply->exit.reason==proc::ExitReason::cancelled || cancellation.stop_requested()){
        result.cancelled=true;result.error="cancelled";
    }
    else if(reply->exit.reason!=proc::ExitReason::exited || reply->exit.code)result.error="backend_failed";
    else if(json){
        const auto& output=reply->output;
        auto decoded=ii::json::read_document(std::string_view(reinterpret_cast<const char*>(output.data()),output.size()),
            {.input_bytes=limit,.string_bytes=limit});
        if(!decoded || (!decoded->is_object() && !decoded->is_array())) result.error="invalid_backend_response";
        else result.data=std::move(*decoded);
    }
    result.ok=result.error.empty();
    return result;
}
bool inside(const std::string& path,const std::string& root) {
    if(path.contains('\0') || !ii::core::valid_utf8(path))return true;
    std::error_code ec;
    const auto checked=fs::weakly_canonical(fio::path(path),ec);
    if(ec || !checked.is_absolute())return true;
    const auto boundary=fio::path(root).lexically_normal();
    for(auto current=checked;;current=current.parent_path()){
        if(current==boundary || fs::equivalent(current,boundary,ec))return true;
        if(current==current.root_path())return false;
    }
}
struct ServerSpec { std::string command; bool tls; bool auth; bool experimental; };
ServerSpec serverSpec(FileServerProtocol protocol) {
    switch (protocol) {
    case FileServerProtocol::Http: return {"http", false, true, false};
    case FileServerProtocol::Https: return {"http", true, true, false};
    case FileServerProtocol::WebDav: return {"webdav", false, true, false};
    case FileServerProtocol::WebDavs: return {"webdav", true, true, false};
    case FileServerProtocol::Ftp: return {"ftp", false, true, false};
    case FileServerProtocol::Ftps: return {"ftps", true, true, false};
    case FileServerProtocol::FtpES: return {"ftpes", true, true, false};
    case FileServerProtocol::Sftp: return {"sftp", false, true, false};
    case FileServerProtocol::S3: return {"s3", false, true, true};
    case FileServerProtocol::S3Tls: return {"s3", true, true, true};
    case FileServerProtocol::Restic: return {"restic", false, true, false};
    case FileServerProtocol::ResticTls: return {"restic", true, true, false};
    case FileServerProtocol::Nfs: return {"nfs", false, false, false};
    }
    return {};
}
std::string validateServer(const FileServerOptions &o, const StorageBridgeOptions &backend) {
#ifdef _WIN32
    // rclone builds its NFS server only for Unix. Report platform support
    // before claiming a launch and waiting for a child to exit.
    if (o.protocol == FileServerProtocol::Nfs) return "unsupported_protocol";
#endif
    const auto spec = serverSpec(o.protocol);
    const bool pythonFtp = spec.command == "ftps" || spec.command == "ftpes";
    auto error = validateBackend(backend, !pythonFtp);
    if (!error.empty()) return error;
    error = validateLocation(o.root, backend);
    if (!error.empty()) return error;
    if (!remoteLocation(o.root)) {
        const auto root=fio::path(o.root);
        std::error_code ec;
        if (!fio::ordinary(root,true) || fs::canonical(root,ec)!=root.lexically_normal() || ec) return "invalid_root";
        if (inside(backend.runtimeDirectory, o.root)
            || (!backend.configFile.empty() && inside(backend.configFile, o.root))
            || (!o.privateKey.empty() && inside(o.privateKey, o.root))) return "secrets_inside_exported_root";
    }
    if (!o.port || o.address.is_multicast()) return "invalid_listen_address";
    if (spec.command.empty()) return "unsupported_protocol";
    if (spec.auth && (o.username.empty() || (o.password.empty() && !(spec.command == "sftp" && !o.authorizedKeys.empty()))))
        return "authentication_required";
    if (o.username.contains(':') || o.username.contains(',') || o.username.contains('"') || o.username.contains('\0')
        || o.password.contains('\0') || o.username.contains('\n') || o.username.contains('\r')) return "invalid_credentials";
    if (!spec.tls && spec.command != "sftp" && !o.address.is_loopback() && !o.allowCleartext) return "cleartext_disabled";
    if (spec.tls && (!regular(o.certificate) || !privatePath(o.privateKey, false))) return "tls_identity_required";
    if (spec.command == "sftp" && !privatePath(o.privateKey, false)) return "ssh_host_key_required";
    if (spec.command == "sftp" && !o.authorizedKeys.empty() && (!regular(o.authorizedKeys))) return "invalid_authorized_keys";
    if (spec.command == "restic" && o.readOnly) return "readonly_not_supported_by_restic";
    if (spec.command == "ftp" || pythonFtp) {
        const auto range=ii::core::split_fields(o.passivePorts,'-');
        if (range.size()!=2 || range[0].size()>5 || range[1].size()>5) return "invalid_passive_ports";
        const auto first=ii::core::parse_integer<std::uint16_t>(range[0]);
        const auto last=ii::core::parse_integer<std::uint16_t>(range[1]);
        if (!first || !last || !*first || *first>*last) return "invalid_passive_ports";
        if (!o.publicAddress.empty() && !Address::parse(o.publicAddress)) return "invalid_public_address";
    }
    if (pythonFtp) {
        if (!regular(backend.ftpPythonExecutable,true) || !regular(backend.ftpServerScript))
            return "ftp_tls_backend_unavailable";
        if (remoteLocation(o.root)) return "ftp_tls_requires_local_root";
        if (inside(backend.ftpServerScript,o.root)) return "server_script_inside_exported_root";
    }
    return {};
}
} // namespace

struct StorageBridge::Impl final {
    StorageBridgeOptions options;
    std::map<std::string,std::unique_ptr<BridgeJob>> jobs;
};
StorageBridge::StorageBridge(StorageBridgeOptions options, ii::runtime::EventLoop& events)
    :callbacks(events),d(std::make_unique<Impl>()) { d->options=std::move(options); }
StorageBridge::~StorageBridge() {
    for(auto& [id,job]:d->jobs)job->cancel.request_stop();
    d->jobs.clear();
}
std::string StorageBridge::start(const StorageRequest &request) {
    std::random_device entropy;
    const auto id = ii::core::uuid_v4(entropy);
    std::string error = validateBackend(d->options);
    std::vector<std::string> args;
    bool json = false;
    if (error.empty() && request.operation != StorageOperation::Providers) error = validateLocation(request.source, d->options);
    if (error.empty() && (request.operation == StorageOperation::CopyFile || request.operation == StorageOperation::CopyDirectory
        || request.operation == StorageOperation::Check)) error = validateLocation(request.destination, d->options);
    if (error.empty() && request.timeoutMs <= 0) error = "invalid_timeout";
    if (error.empty() && d->jobs.size() >= 4) error = "too_many_transfers";
    switch (request.operation) {
    case StorageOperation::Providers: args = {"config", "providers"}; json = true; break;
    case StorageOperation::List: args = {"lsjson", request.source}; json = true; break;
    case StorageOperation::Stat: args = {"lsjson", request.source, "--stat"}; json = true; break;
    case StorageOperation::CopyFile: args = {"copyto", request.source, request.destination}; break;
    case StorageOperation::CopyDirectory: args = {"copy", request.source, request.destination}; break;
    case StorageOperation::MakeDirectory: args = {"mkdir", request.source}; break;
    case StorageOperation::RemoveFile: args = {"deletefile", request.source}; break;
    case StorageOperation::Check: args = {"check", request.source, request.destination, "--download"}; break;
    default: error = "unsupported_operation";
    }
    if (request.operation == StorageOperation::CopyFile || request.operation == StorageOperation::CopyDirectory) {
        // copyto in rclone 1.75.1 does not enforce --immutable for an existing file.
        // --ignore-existing is required for the documented skip-existing policy.
        if (!request.overwrite) args.push_back("--ignore-existing");
        args.push_back("--checksum");
        args.push_back("--local-no-set-modtime");
    }
    if (!error.empty()) {
        StorageResult result; result.error = error;
        callbacks.defer([this, id, result] { finished.publish(id, result); });
        return id;
    }
    const auto delivery=callbacks.events.on_signal([this,id] {
        auto job=d->jobs.extract(id);
        if(job.empty())return;
        job.mapped()->worker.join();
        finished.publish(id,std::move(job.mapped()->result));
    });
    if(!delivery)return {};
    auto owned=std::make_unique<BridgeJob>();
    owned->terminal=delivery.token;
    auto* job=owned.get();
    const auto common=commonArguments(d->options);
    args.insert(args.end(),common.begin(),common.end());
    auto child=launchOptions(executable(d->options),std::move(args),d->options,environment(d->options),json);
    d->jobs.emplace(id,std::move(owned));
    try {
        job->worker=std::jthread([job,sender=callbacks.events.sender(),child=std::move(child),json,timeout=request.timeoutMs]{
            try {job->result=runStorage(child,json,timeout,job->cancel);}
            catch (...) { job->result.error="backend_failed"; }
            sender.signal(job->terminal,ii::runtime::Clock::now());
        });
    } catch (...) {d->jobs.erase(id);return {};}
    return id;
}
void StorageBridge::cancel(const std::string& id) {
    if(auto it=d->jobs.find(id);it!=d->jobs.end())it->second->cancel.request_stop();
}

struct FileProtocolServer::Impl final {
    StorageBridgeOptions backend;
    std::optional<proc::Process> process;
    std::string error;
    bool stopping=false;
    ii::runtime::Alarm monitor;
    ii::core::Deadline grace;
    explicit Impl(ii::runtime::EventLoop& loop): monitor(loop) {}
};

FileProtocolServer::FileProtocolServer(StorageBridgeOptions backend,ii::runtime::EventLoop& events)
    : callbacks(events),d(std::make_unique<Impl>(events)) {
    d->backend=std::move(backend);
    d->monitor.elapsed=[this]{
        if(!d->process)return;
        auto status=d->process->poll();
        if(status && !*status && !d->grace.expired())return;
        d->monitor.stop();
        d->process.reset();
        const ii::runtime::Observed<FileProtocolServer> owner(this);
        if(!d->stopping){d->error="server_exited";failed.publish(d->error);}
        if(owner && !d->process)stopped.publish();
    };
}
FileProtocolServer::~FileProtocolServer() = default;
bool FileProtocolServer::start(const FileServerOptions &options) {
    if (d->process) { d->error = "already_running"; return false; }
    d->error = validateServer(options, d->backend);
    if (!d->error.empty()) return false;
    d->stopping = false;
    const auto spec = serverSpec(options.protocol);
    const bool pythonFtp = spec.command == "ftps" || spec.command == "ftpes";
    std::string address = std::string(options.address.string());
    if (options.address.family() == ii::network::AddressFamily::ipv6) address = '[' + address + ']';
    std::vector<std::string> args{"serve", spec.command, options.root, "--addr", address + ':' + std::to_string(options.port)};
    if (options.readOnly) args.push_back("--read-only");
    if (spec.tls && !pythonFtp) {
        args.insert(args.end(),{"--cert", options.certificate, "--key", options.privateKey});
        if (spec.command != "ftp") args.insert(args.end(),{"--min-tls-version", "tls1.2"});
    }
    if (spec.command == "sftp") args.insert(args.end(),{"--key", options.privateKey, "--authorized-keys",
        options.authorizedKeys.empty() ? emptyConfig : options.authorizedKeys});
    if (spec.command == "nfs" && !options.readOnly)
        args.insert(args.end(),{"--vfs-cache-mode", "full", "--vfs-write-back", "0s"});
    if (spec.command == "ftp") {
        args.insert(args.end(),{"--passive-port", options.passivePorts});
        if (!options.publicAddress.empty()) args.insert(args.end(),{"--public-ip", options.publicAddress});
    }
    auto env = environment(d->backend);
    if (spec.command == "s3") {
        auto pair = options.username + ',' + std::string(options.password);
        for(std::size_t i=0;(i=pair.find('"',i))!=pair.npos;i+=2)pair.insert(i,1,'"');
        env["RCLONE_AUTH_KEY"] = '"' + pair + '"';
    } else if (spec.auth && !pythonFtp) {
        env["RCLONE_USER"] = options.username;
        if (!options.password.empty()) env["RCLONE_PASS"] = std::string(options.password);
    }
    // Never enable symlink following or user-supplied auth-proxy commands.
    if (pythonFtp) {
        args = {"-B", d->backend.ftpServerScript, "--root", options.root, "--address", std::string(options.address.string()),
            "--port", std::to_string(options.port), "--certificate", options.certificate, "--key", options.privateKey,
            "--passive-ports", options.passivePorts};
        if (spec.command == "ftps") args.push_back("--implicit");
        if (options.readOnly) args.push_back("--read-only");
        if (!options.publicAddress.empty()) args.insert(args.end(),{"--public-address", options.publicAddress});
        env["IIWEBSERVER_FTP_USER"] = options.username;
        env["IIWEBSERVER_FTP_PASSWORD"] = std::string(options.password);
    } else {
        const auto common = commonArguments(d->backend);
        args.insert(args.end(),common.begin(),common.end());
    }
    auto child = launchOptions(pythonFtp ? d->backend.ftpPythonExecutable : executable(d->backend),
        std::move(args),d->backend,std::move(env),false);
    auto launched=proc::Process::start(child);
    if(!launched){d->error="backend_start_failed";return false;}
    d->grace={};
    d->process.emplace(std::move(*launched));
    const auto id=d->process->id();
    if(!d->monitor.repeat(50ms) || !callbacks.defer([this,id] {
        if(d->process && d->process->id()==id && !d->stopping)started.publish();
    })){
        d->monitor.stop();d->process.reset();d->error="backend_start_failed";return false;
    }
    return true;
}
void FileProtocolServer::stop() {
    if (!d->process || d->stopping) return;
    d->stopping = true;
#ifndef _WIN32
    if(d->process->send_signal(SIGTERM,proc::SignalTarget::group)){
        d->grace=ii::core::Deadline::after(2s);return;
    }
#endif
    d->grace=ii::core::Deadline::after(0s);
}
bool FileProtocolServer::isRunning() const { return d->process.has_value(); }
std::string FileProtocolServer::errorString() const { return d->error; }
} // namespace iiWebServer
#else
// Mobile and sandbox hosts retain the same public API and fail explicitly
// when launching an external protocol service is unavailable.
namespace iiWebServer {
struct StorageBridge::Impl {};
StorageBridge::StorageBridge(StorageBridgeOptions, ii::runtime::EventLoop& events) : callbacks(events), d(std::make_unique<Impl>()) {
}
StorageBridge::~StorageBridge() = default;
std::string StorageBridge::start(const StorageRequest &) {
    std::random_device entropy;
    const auto id = ii::core::uuid_v4(entropy);
    callbacks.defer([this, id] {
        StorageResult r; r.error = "external_backend_disabled"; finished.publish(id, r);
    });
    return id;
}
void StorageBridge::cancel(const std::string &) {}
struct FileProtocolServer::Impl {};
FileProtocolServer::FileProtocolServer(StorageBridgeOptions, ii::runtime::EventLoop& events) : callbacks(events), d(std::make_unique<Impl>()) {}
FileProtocolServer::~FileProtocolServer() = default;
bool FileProtocolServer::start(const FileServerOptions &) { return false; }
void FileProtocolServer::stop() {}
bool FileProtocolServer::isRunning() const { return false; }
std::string FileProtocolServer::errorString() const { return "external_backend_disabled"; }
} // namespace iiWebServer
#endif
