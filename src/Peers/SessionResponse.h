#pragma once

#include <optional>
#include <string>
#include <utility>

namespace ii::network { struct HttpResponse; }

namespace iiWebServer::detail {
// Accept only a complete, bounded account-session response. The caller retains
// responsibility for the account identity length and expiration policy.
[[nodiscard]] std::optional<std::string> accountSessionSubject(const ii::network::HttpResponse& response);
// The device is meaningful only when returned with the verified account by the
// authority's native application session operation.
[[nodiscard]] std::optional<std::pair<std::string, std::string>> accountDeviceSession(const ii::network::HttpResponse& response);
}
