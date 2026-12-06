#pragma once

#include <string>
#include "dtn_edge/transport.hpp"

class HttpManager : public ITransport {
public:
    // Constructeur : adresse serveur, port (ex: 8000), route (ex: "/messages"), timeout (3s)
    HttpManager(
        std::string host,
        int port,
        std::string endpoint = "/messages",
        int timeout_seconds = 3
    );

    const char* name() const noexcept override { return "http"; }

    // Envoie le message en HTTP POST et attend une confirmation JSON contenant son ID
    bool send_and_wait_ack(const Message& message) override;

private:
    std::string host_;
    int port_;
    std::string endpoint_;
    int timeout_seconds_;
};