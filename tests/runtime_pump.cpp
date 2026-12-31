#include "EventWait.h"
#include <chrono>
#include <memory>
#include <thread>
using namespace std::chrono_literals;
int main() {
    auto loop = std::make_shared<ii::runtime::EventLoop>(64);
    CTEST_CHECK(loop->poll()==0 && !loop->next_deadline());
    auto sender=loop->sender();
    bool called=false,admitted=false;
    std::thread producer([&]{admitted=bool(sender.post([&]{called=true;}));});
    producer.join();
    CTEST_CHECK(admitted);
    CTEST_CHECK(web_test::waitFor(*loop,[&]{return called;},2000));
    bool expired=false;
    CTEST_CHECK(sender.after(30ms,[&]{expired=true;}));
    CTEST_CHECK(web_test::waitFor(*loop,[&]{return expired;},2000));
    CTEST_CHECK(!loop->next_deadline());
    auto weak=std::weak_ptr(loop);
    CTEST_CHECK(sender.post([&]{loop.reset();}));
    // Retain only the active poll call, exactly as a native host does.
    { auto dispatch=loop;dispatch->poll(); }
    CTEST_CHECK(weak.expired());
    CTEST_CHECK(!sender.post([]{}));
}
