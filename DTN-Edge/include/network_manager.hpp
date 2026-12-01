#pragma once

#include "message.hpp"
#include <string>

class NetworkManager {
public:
    NetworkManager(
        std::string host,
        int port,
        int timeout_seconds = 3
    );

    bool send_and_wait_ack(const Message& message);

private:
    std::string host_;
    int port_;
    int timeout_seconds_;
};