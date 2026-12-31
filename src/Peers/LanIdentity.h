#pragma once
#include <string>
#include <vector>

#include "NetworkTypes.h"
namespace iiWebServer {
TlsConfiguration createLanIdentity(const std::vector<std::string> &addresses);
}
