#include "HostPolicyC.h"
#include "HostPolicy.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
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
        QJsonParseError stateError{}, commandError{};
        const auto stateDocument = QJsonDocument::fromJson(QByteArray(state, qsizetype(stateSize)), &stateError);
        const auto commandDocument = QJsonDocument::fromJson(QByteArray(command, qsizetype(commandSize)), &commandError);
        if (stateError.error != QJsonParseError::NoError || !stateDocument.isObject()
            || commandError.error != QJsonParseError::NoError || !commandDocument.isObject()) return -2;
        const auto result = iiWebServer::HostPolicy{}.execute(stateDocument.object(), commandDocument.object(),
            static_cast<iiWebServer::HostPolicyAuthority>(authority));
        const auto bytes = QJsonDocument(QJsonObject{{"state", result.state}, {"response", result.response}})
                               .toJson(QJsonDocument::Compact);
        *size = size_t(bytes.size());
        if (capacity < *size || !output) return 1;
        std::memcpy(output, bytes.constData(), *size);
        return 0;
    } catch (...) {
        *size = 0;
        return -3;
    }
}
