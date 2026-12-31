#include <string>
#include <iiSDKCore/Runtime/Callbacks.h>
#include "CTestSupport.h"
#include "SignalRecorder.h"

struct CustomPayload { int number; std::string text; };

struct SignalFixture final {
    ii::runtime::EventLoop loop;
    ii::runtime::CallbackScope callbacks{loop};
    ii::runtime::Event<std::string,bool> event;
    ii::runtime::Event<CustomPayload> custom;
};
int main(int argc, char** argv)
{
    web_test::CTestRunner runner;
    runner.run("capturesArgumentsAndWaitsForTheNextSignal", [] {
        SignalFixture sender;
        web_test::SignalRecorder records(&sender, &SignalFixture::event);
        sender.event.publish("first", true);
        CTEST_COMPARE(records.size(), 1);
        CTEST_COMPARE(std::get<0>(records[0]), std::string("first"));
        CTEST_CHECK(std::get<1>(records[0]));
        (void)sender.loop.post([&] { sender.event.publish("second", false); });
        CTEST_CHECK(records.wait(1000));
        CTEST_COMPARE(records.size(), 2);
        CTEST_COMPARE(std::get<0>(records[1]), std::string("second"));
        CTEST_CHECK(!std::get<1>(records[1]));
        CTEST_CHECK(!records.wait(0));
    });
    runner.run("preservesCustomPayload", [] {
        SignalFixture sender;
        web_test::SignalRecorder records(&sender, &SignalFixture::custom);
        sender.custom.publish({42, "payload"});
        CTEST_COMPARE(records.size(), 1);
        const auto payload = std::get<0>(records[0]);
        CTEST_COMPARE(payload.number, 42);
        CTEST_COMPARE(payload.text, std::string("payload"));
    });
    runner.run("disconnectsWhenRecorderIsDestroyed", [] {
        SignalFixture sender;
        {
            web_test::SignalRecorder records(&sender, &SignalFixture::event);
            sender.event.publish("first", true);
            CTEST_COMPARE(records.count(), 1);
        }
        sender.event.publish("after", true);
    });
    runner.run("rejectsMissingSender", [] {
        SignalFixture* sender = nullptr;
        CTEST_THROWS(std::runtime_error, web_test::SignalRecorder(sender, &SignalFixture::event));
    });
    return runner.result();
}

