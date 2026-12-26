#pragma once

namespace iiWebServer::detail {

// Publish one synchronous Qt notification on the transport owner's thread.
// The receiver can throw after consuming the event, so never retry or log
// through it. The caller must still recheck lifetime and session identity
// before accessing its own state or sending a second notification.
template<class Publish>
void notifyReceiver(Publish publish) noexcept {
    try { publish(); }
    catch (...) { /* The operation that produced this event is already final. */ }
}
} // namespace iiWebServer::detail
