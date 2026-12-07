#pragma once

#include "dtn_edge/config.hpp"
#include "dtn_edge/transport.hpp"

#include <string>

class HttpManager : public ITransport {
public:
    // Historical constructor kept for the transport tests and simple callers.
    HttpManager(
        std::string host,
        int port,
        std::string endpoint = "/messages",
        int timeout_seconds = 3
    );

    // Configuration-driven constructor used by the daemon.
    explicit HttpManager(const dtn::HttpConfig& config);

    const char* name() const noexcept override { return "http"; }

    // Envoie le message en HTTP POST et attend une confirmation JSON contenant son ID
    bool send_and_wait_ack(const Message& message) override;

private:
    dtn::HttpConfig config_;
};
