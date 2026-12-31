#pragma once
#include <NetworkTransport.h>
#include <deque>
#include <memory>

/// Raw TCP for loopback HTTP fault injection. The fixture owns its accepted
/// streams until the end of the case. Application sockets use iiNetwork.
class TestTcpSocket final {
public:
    ii::runtime::CallbackScope callbacks;
    ii::runtime::Event<> readyRead;
    explicit TestTcpSocket(std::unique_ptr<ii::network::Tcp> value,ii::runtime::EventLoop& loop)
        : callbacks(loop), stream(std::move(value)) {
        stream->readable=[this]{readyRead.publish();};
    }
    ~TestTcpSocket(){stream->readable={};stream->close();}
    std::string readAll(){return stream->read();}
    void write(const std::string& bytes){(void)stream->write(bytes);}
    void disconnectFromHost(){stream->close(true);}
private:
    std::unique_ptr<ii::network::Tcp> stream;
};
class TestTcpServer final {
public:
    ii::runtime::CallbackScope callbacks;
    ii::runtime::Event<> newConnection;
    explicit TestTcpServer(ii::runtime::EventLoop& loop):callbacks(loop),listener(loop) {
        listener.accepted=[this](auto stream) {
            clients.push_back(std::make_unique<TestTcpSocket>(std::move(stream),callbacks.events));
            pending.push_back(clients.back().get());
            newConnection.publish();
        };
    }
    bool listen(const iiWebServer::Address& address){return bool(listener.listen({address,0}));}
    std::uint16_t serverPort() const{return listener.port();}
    TestTcpSocket* nextPendingConnection(){
        auto* value=pending.front(); pending.pop_front();return value;
    }
private:
    std::deque<std::unique_ptr<TestTcpSocket>> clients;
    std::deque<TestTcpSocket*> pending;
    ii::network::Listener listener;
};
