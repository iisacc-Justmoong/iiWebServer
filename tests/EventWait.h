#pragma once
#include "CTestSupport.h"
#include <iiSDKCore/Runtime/Callbacks.h>
#include <chrono>
#include <thread>

namespace web_test {
/// Pump only the loop owned by the current fixture. No other test, GUI
/// or background dispatcher can satisfy this wait.
template<class Predicate> bool waitFor(ii::runtime::EventLoop& loop, Predicate&& check, int timeoutMs) {
    const auto end=std::chrono::steady_clock::now()+std::chrono::milliseconds(timeoutMs);
    // Dispatch due notifications before observing the state they report.
    for (;;) {
        const auto count=loop.poll();
        if (check()) return true;
        if (std::chrono::steady_clock::now()>=end) return false;
        if (!count) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
inline void processFor(ii::runtime::EventLoop& loop,int delay) {
    (void)waitFor(loop,[]{return false;},delay);
}
inline std::int64_t nowMillis(){
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
}
using web_test::nowMillis;
#define CTEST_WAIT_VERIFY(expression, timeout_ms) \
    do { \
        if (!::web_test::waitFor(events, [&] { return bool(expression); }, (timeout_ms))) \
            ::web_test::fail(__FILE__, __LINE__, "timed out waiting for " #expression); \
    } while (false)

#define CTEST_WAIT_DEFAULT(expression) CTEST_WAIT_VERIFY(expression, 5000)

#define CTEST_WAIT_COMPARE_TIMEOUT(actual, expected, timeout_ms) \
    CTEST_WAIT_VERIFY(((actual) == (expected)), (timeout_ms))
#define CTEST_WAIT_COMPARE(actual, expected) CTEST_WAIT_COMPARE_TIMEOUT(actual, expected, 5000)

#define CTEST_WAIT_MESSAGE_DEFAULT(expression, message) \
    do { \
        if (!::web_test::waitFor(events, [&] { return bool(expression); }, 5000)) \
            ::web_test::fail(__FILE__, __LINE__, (message)); \
    } while (false)
