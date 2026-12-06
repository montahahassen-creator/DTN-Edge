#pragma once

#include "dtn_edge/transport.hpp"
#include <string>

class NetworkManager : public ITransport {
public:
    NetworkManager(
        std::string host,
        int port,
        int timeout_seconds = 3
    );

    const char* name() const noexcept override { return "tcp"; }

    bool send_and_wait_ack(const Message& message) override;

private:
    std::string host_;
    int port_;
    int timeout_seconds_;
};