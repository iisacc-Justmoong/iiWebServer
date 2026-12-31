#include <string>
#include <regex>
#include "PairingLink.h"
#include "Protocol.h"

namespace iiWebServer {
namespace {
bool valid(const PairingLink &link) {
    static const std::regex codePattern("^[a-f0-9]{64}$");
    return protocol::endpoint(link.relayUrl, "wss", "ws") && protocol::identifier(link.hostId)
        && std::regex_search(link.code, codePattern);
}
}
std::string PairingLink::encode() const {
    if (!valid(*this)) return {};
    const auto text = "society://pair?v=1&relay=" + ii::core::percent_encode(relayUrl)
        + "&host=" + ii::core::percent_encode(hostId) + "&code=" + code;
    return text.size() <= 2048 ? text : std::string{};
}
bool PairingLink::decode(const std::string& text, PairingLink* result) {
    if (!result || text.size() > 2048) return false;
    const auto fields = protocol::pairingFields(text, {"v","relay","host","code"});
    if (fields.empty() || fields.at("v") != "1") return false;
    PairingLink candidate{fields.at("relay"),fields.at("host"),fields.at("code")};
    if (!valid(candidate)) return false;
    *result = std::move(candidate);
    return true;
}
}
