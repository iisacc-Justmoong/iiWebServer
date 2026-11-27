#pragma once

#include "iiWebServerExport.h"
#include <QString>
#include <QtGlobal>
#include <optional>

namespace iiWebServer {

/// File-system root identity for detecting replacement within the current
/// mount lifetime. It is not a persistent hardware or S.M.A.R.T. identifier.
struct IIWEBSERVER_EXPORT VolumeRootIdentity {
    quint64 device = 0;
    quint64 file = 0;
};

/// Explicit read-only access to one root. Supplying an expected identity makes
/// a replaced root fail closed. The caller owns the path and identity values.
struct IIWEBSERVER_EXPORT VolumeProbeRequest {
    QString root;
    std::optional<VolumeRootIdentity> expected;
};

/// One observation. Capacity and identity are valid only when connected is
/// true. On failure, error identifies the failure without OS-specific details.
struct IIWEBSERVER_EXPORT VolumeProbeResult {
    bool connected = false;
    VolumeRootIdentity identity;
    quint64 totalBytes = 0;
    quint64 availableBytes = 0;
    QString error;
};

/// Reads identity and capacity for the explicitly supplied root only. It does
/// not schedule observations, retain handles, read S.M.A.R.T. or mutate files.
/// Concurrent calls are independent; the filesystem may change between calls.
class IIWEBSERVER_EXPORT VolumeProbe final {
public:
    /// Probe once. Intermediate symbolic links and mount policies must also be
    /// checked by the caller when the root is first registered. A changed final
    /// root or unsupported platform is reported as an explicit failure.
    [[nodiscard]] VolumeProbeResult execute(const VolumeProbeRequest &request) const;
};
} // namespace iiWebServer
