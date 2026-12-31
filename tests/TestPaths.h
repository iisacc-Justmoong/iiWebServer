#pragma once
#include <FileOperations.h>
#include <iiSDKCore/Core/Text/Uri.h>
#include <cstdlib>
#include <stdexcept>

namespace testFiles=iiFileProvider::native;
namespace fio=iiFileProvider::fsio;
inline std::string testDirectory() {
    const auto* root=std::getenv("IIWEBSERVER_TEST_DIRECTORY");
    if (!root || !*root) throw std::runtime_error("IIWEBSERVER_TEST_DIRECTORY is required");
    return fio::text(fio::path(root));
}
inline std::string fileUrl(const std::string& path) {
    std::string encoded;
#ifdef _WIN32
    encoded.push_back('/');
#endif
    for(const auto c:path)
        if(c=='/' || c==':')encoded+=c;
        else encoded+=ii::core::percent_encode(std::string_view(&c,1));
    return "file://"+encoded;
}
inline bool createDir(const std::string& path) {
    testFiles::File::createDirectories(fio::path(path));
    return fio::ordinary(fio::path(path),true);
}
inline bool createLink(const std::string& target,const std::string& link) {
    std::error_code ec;
    std::filesystem::create_directory_symlink(fio::path(target),fio::path(link),ec);
    return !ec;
}
