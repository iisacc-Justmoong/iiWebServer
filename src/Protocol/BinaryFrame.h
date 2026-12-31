#pragma once
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <string>
#include <vector>

#include <cstdint>
#include <array>

namespace iiWebServer::protocol {
// Private local transport codec. Only the three existing file-data fields can
// become binary. Pairing/control messages and relay traffic keep JSON framing.
class BinaryFrame final {
    static auto paths() {
        return std::array<std::vector<std::string>, 3>{{{"payload", "message", "data"}, {"result", "result", "data"}, {"result", "data"}}};
    }
    static ii::json::Item at(ii::json::Object object, const std::vector<std::string> &path) {
        for (int i = 0; i + 1 < path.size(); ++i) {
            if (!object.field(path[i]).is_object()) return {};
            object = object.field(path[i]).object();
        }
        return object.field(path.back());
    }
    static ii::json::Object replace(ii::json::Object object, const std::vector<std::string> &path, int index, const ii::json::Item &value) {
        if (index + 1 == path.size()) {
            if (value.missing()) object.erase(path[index]); else object.set(path[index], value);
        } else object.set(path[index], replace(object.field(path[index]).object(), path, index + 1, value));
        return object;
    }
public:
    static constexpr std::ptrdiff_t MaximumPayload = 256 * 1024, MaximumHeader = 64 * 1024;
    static std::string encode(const ii::json::Object &message) {
        const auto candidates = paths();
        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto value = at(message, candidates[i]); if (!value.is_text()) continue;
            const auto text = value.text();
            if (text.size() > (MaximumPayload + 2) / 3 * 4) continue;
            const auto data = ii::core::decode_base64(text);
            if (!data || data->empty() || data->size() > MaximumPayload || ii::core::encode_base64(*data) != text) continue;
            const auto header = ii::json::serialize(ii::json::Object{{"path", int(i)},
                {"message", replace(message, candidates[i], 0, ii::json::Item{})}});
            if (header.size() > MaximumHeader) return {};
            std::string frame("ISB1"); const auto size = std::uint32_t(header.size());
            for (int shift : {24,16,8,0}) frame.push_back(static_cast<char>(size >> shift)); frame += header; frame += *data;
            return frame;
        }
        return {};
    }
    static ii::json::Object decode(const std::string &frame) {
        if (frame.size() < 9 || frame.size() > MaximumHeader + MaximumPayload + 8 || !frame.starts_with("ISB1")) return {};
        std::uint32_t size = 0;
        for (int i = 4; i < 8; ++i) size = (size << 8) | static_cast<unsigned char>(frame[i]);
        if (!size || size > MaximumHeader || size >= frame.size() - 8 || frame.size() - 8 - size > MaximumPayload) return {};
        const auto document = ii::json::read_document(frame.substr(8, size)).value_or(ii::json::Item{});
        if (!document.is_object()) return {};
        const auto header = document.object(); const auto path = header.field("path").int32(-1); const auto candidates = paths();
        if (header.size() != 2 || path < 0 || path >= int(candidates.size()) || header.field("path").number() != path
            || !header.field("message").is_object()) return {};
        const auto message = header.field("message").object();
        auto parent = message;
        for (int i = 0; i + 1 < candidates[path].size(); ++i) {
            if (!parent.field(candidates[path][i]).is_object()) return {};
            parent = parent.field(candidates[path][i]).object();
        }
        if (parent.contains("data")) return {};
        return replace(message, candidates[path], 0, std::string(ii::core::encode_base64(frame.substr(8 + size))));
    }
};
}
