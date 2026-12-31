#pragma once
#include <string>


#include <iiWebServer/HttpServer.h>

#include "iiWebServerExport.h"

namespace iiWebServer {

/// Minimal consumer linkage check.
[[nodiscard]] IIWEBSERVER_EXPORT std::string helloWorld();

} // namespace iiWebServer

#include "WebServer.h"
#include "PairingLink.h"
#include "LanPeer.h"
#include "Transfer.h"
#include "StorageBridge.h"

#include "HostPolicy.h"
#include "VolumeProbe.h"
