#pragma once
#include <string>

#include "iiWebServerExport.h"

namespace iiWebServer {
// An untrusted QR payload. Parsing never opens a URL or supplies credentials.
struct IIWEBSERVER_EXPORT PairingLink {
    std::string relayUrl;
    std::string hostId;
    std::string code;
    std::string encode() const;
    static bool decode(const std::string &text, PairingLink *result);
};
}
