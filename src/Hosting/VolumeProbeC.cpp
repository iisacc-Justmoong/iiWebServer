#include "VolumeProbeC.h"
#include "VolumeProbe.h"
#include <QByteArray>

extern "C" int iiwebserver_volume_probe(const char *root, size_t rootSize, int hasExpected,
    uint64_t device, uint64_t file, struct iiwebserver_volume_probe_result *output)
{
    if (!output) return -1;
    *output = {};
    if (!root || rootSize > 16384 || (hasExpected != 0 && hasExpected != 1)) return -1;
    try {
        const QByteArray bytes(root, qsizetype(rootSize));
        const QString path = QString::fromUtf8(bytes);
        if (path.toUtf8() != bytes) return 1;
        iiWebServer::VolumeProbeRequest request{path, std::nullopt};
        if (hasExpected) request.expected = iiWebServer::VolumeRootIdentity{device, file};
        const auto observed = iiWebServer::VolumeProbe{}.execute(request);
        if (!observed.connected) {
            if (observed.error == "invalid_root") return 1;
            if (observed.error == "root_unavailable") return 2;
            if (observed.error == "root_changed") return 3;
            if (observed.error == "capacity_unavailable") return 4;
            if (observed.error == "unsupported_platform") return 5;
            return -1;
        }
        *output = {observed.identity.device, observed.identity.file,
                   observed.totalBytes, observed.availableBytes};
        return 0;
    } catch (...) {
        return -1;
    }
}
