#pragma once
#include <FileOperations.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Arguments.h>
#include <iiSDKCore/Core/Text/Uri.h>
#include <cstdio>
#include <iostream>

namespace cli {
/// Consume the caller's private configuration only once. Reject symlinks and
/// oversized files before allocating the JSON document.
inline ii::json::Object readPrivateObject(const std::string& path,std::string& error) {
    namespace fs=std::filesystem;
    const auto location=iiFileProvider::fsio::path(path);
    std::error_code ec;
    if(!iiFileProvider::fsio::ordinary(location) || fs::file_size(location,ec)>64*1024 || ec) {
        error="invalid_config_file";return {};
    }
#ifndef _WIN32
    constexpr auto forbidden=fs::perms::group_all|fs::perms::others_all;
    if((fs::status(location,ec).permissions()&forbidden)!=fs::perms::none || ec){
        error="private_config_required";return {};
    }
#endif
    try {
        auto doc=ii::json::read_document(iiFileProvider::native::File::read(location,64*1024));
        if(!doc || !doc->is_object()){error="invalid_config_json";return {};}
        return doc->object();
    }catch(...){error="config_read_failed";return {};}
}
#include <iiJson/Document.h>
#include <string>
inline void print(const ii::json::Object &value) {
    const auto data = ii::json::serialize(value) + '\n';
    std::fwrite(data.data(), 1, size_t(data.size()), stdout);
    std::fflush(stdout);
}
inline int failure(const std::string &error) { print({{"ok", false}, {"error", error}}); return 2; }
}
