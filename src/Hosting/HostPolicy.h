#pragma once
#include <iiJson/Document.h>


#include "iiWebServerExport.h"

namespace iiWebServer {

/// New policy snapshot and the result of one command. Both values belong to
/// the caller; no references to the input survive the call.
struct IIWEBSERVER_EXPORT HostPolicyResult {
    ii::json::Object state;
    ii::json::Object response;
};

/// The caller selects the trust boundary independently of the JSON payload.
/// Control and observation are only for trusted local orchestration; request
/// permits only the read-only remote-facing decisions.
enum class HostPolicyAuthority { Control = 0, Observation = 1, Request = 2 };

/// Stateless, synchronous policy evaluation for independently registered roots.
/// The caller authenticates identities, validates the actual filesystem and
/// serializes changes to the returned snapshot. No OS resources are accessed.
/// Separate calls are thread-safe when their input snapshots are not modified.
class IIWEBSERVER_EXPORT HostPolicy final {
public:
    /// Evaluate a single local management, authorization or observation
    /// command. An empty state creates an empty snapshot. Invalid input fails
    /// closed and returns the original state, without an external side effect.
    [[nodiscard]] HostPolicyResult execute(const ii::json::Object &state,
                                           const ii::json::Object &command,
                                           HostPolicyAuthority authority) const;
};

} // namespace iiWebServer
