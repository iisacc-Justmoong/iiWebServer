#pragma once
#include <string>

#include "iiWebServerExport.h"
#include <iiNetwork/Tls.h>

namespace iiWebServer {
using Address = ii::network::IpAddress;
using TlsConfiguration = ii::network::TlsOptions;
IIWEBSERVER_EXPORT std::string certificateFingerprint(const TlsConfiguration &);
IIWEBSERVER_EXPORT bool hasIdentity(const TlsConfiguration &);
}
