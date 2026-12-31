#pragma once
#include "EventWait.h"
#include <tuple>
#include <vector>
#include <stdexcept>

namespace web_test {
/// Record owned values so tests can inspect notifications after the source
/// has retired. A destroyed recorder stops observing synchronously.
template<class Signature> class SignalRecorder;
template<class Sender,class... Args>
class SignalRecorder<ii::runtime::Event<Args...> Sender::*> final {
    using Row=std::tuple<Args...>;
    std::vector<Row> rows;
    ii::runtime::CallbackScope receiver;
    static auto& loop(Sender* sender) {
        if (!sender) throw std::runtime_error("Missing event sender");
        return sender->callbacks.events;
    }
public:
    SignalRecorder(Sender* sender, ii::runtime::Event<Args...> Sender::* event) : receiver(loop(sender)) {
        (sender->*event).subscribe(receiver,[this](const Args&... args){rows.emplace_back(args...);});
    }
    int size() const {return int(rows.size());}
    int count() const {return size();}
    bool empty() const {return rows.empty();}
    auto begin() const {return rows.begin();}
    auto end() const {return rows.end();}
    const Row& operator[](std::size_t i) const {return rows.at(i);}
    bool wait(int timeout=5000) {
        const auto before=size();
        return waitFor(receiver.events,[&]{return size()>before;},timeout);
    }
};
template<class Sender,class... Args>
SignalRecorder(Sender*,ii::runtime::Event<Args...> Sender::*) -> SignalRecorder<ii::runtime::Event<Args...> Sender::*>;
}
