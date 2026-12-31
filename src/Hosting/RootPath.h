#pragma once
#include <FileOperations.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <iiSDKCore/Core/Text/Encoding.h>

namespace iiWebServer::detail {
/// Reject alternate spellings before grants are indexed. Root authorization
/// is purely lexical; the actual mount identity is checked by VolumeProbe.
inline bool absoluteRoot(std::string_view text) {
    if (text.empty() || !ii::core::valid_utf8(text) || text.contains('\0') || text.contains('\\')
        || ii::core::utf16_units(text) > 4096) return false;
    const auto root = iiFileProvider::fsio::path(text);
    return root.is_absolute() && (root == root.root_path() || !text.ends_with('/'))
        && iiFileProvider::fsio::text(root.lexically_normal()) == text;
}
}
