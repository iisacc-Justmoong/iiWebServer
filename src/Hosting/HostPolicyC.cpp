#include <iiJson/Document.h>
#include <string>
#include <string_view>
#include "HostPolicyC.h"
#include "HostPolicy.h"

#include <cstring>

extern "C" int iiwebserver_host_policy_json(const char *state, size_t stateSize,
    const char *command, size_t commandSize, int authority, char *output, size_t capacity, size_t *size)
{
    constexpr size_t limit = 4 * 1024 * 1024;
    if (!size || !state || !command || (!output && capacity != 0)
        || stateSize > limit || commandSize > limit || authority < IIWEBSERVER_HOST_CONTROL
        || authority > IIWEBSERVER_HOST_REQUEST) return -1;
    *size = 0;
    try {
        const auto stateDocument = ii::json::read_document(std::string_view(state,stateSize));
        const auto commandDocument = ii::json::read_document(std::string_view(command,commandSize));
        if (!stateDocument || !commandDocument || !stateDocument->is_object() || !commandDocument->is_object()) return -2;
        const auto result = iiWebServer::HostPolicy{}.execute(stateDocument->object(), commandDocument->object(),
            static_cast<iiWebServer::HostPolicyAuthority>(authority));
        const auto bytes = ii::json::serialize(ii::json::Object{{"state", result.state}, {"response", result.response}});
        *size = size_t(bytes.size());
        if (capacity < *size || !output) return 1;
        std::memcpy(output, bytes.data(), *size);
        return 0;
    } catch (...) {
        *size = 0;
        return -3;
    }
}
