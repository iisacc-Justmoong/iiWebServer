#pragma once
#include "NetworkTransport.h"
#include <map>
#include <memory>

namespace iiWebServer::detail {
/// One owner for each accepted or outgoing socket. The wire layer keeps
/// callbacks scoped to one dispatch thread. Retiring a connection clears
/// observer handles immediately, so a nested restart cannot see a stale peer.
class ConnectionStore final {
    std::map<WebSocket*,std::unique_ptr<WebSocket>> sockets_;
public:
    WebSocket* adopt(std::unique_ptr<WebSocket> socket) {
        auto* key = socket.get();
        if (key) sockets_.emplace(key, std::move(socket));
        return key;
    }
    // A caller that compares outstanding request identities retains
    // the returned object until its current dispatch finishes.
    std::unique_ptr<WebSocket> retire(WebSocket* socket) {
        // Detach before destroying. Destruction can cancel a pending read.
        auto node = sockets_.extract(socket);
        return node.empty() ? nullptr : std::move(node.mapped());
    }
};
}
