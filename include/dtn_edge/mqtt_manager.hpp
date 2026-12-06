#pragma once

#include "dtn_edge/transport.hpp"

#include <string>

// Transport MQTT 3.1.1 minimal (sans dependance externe).
// Pour chaque message : CONNECT -> CONNACK -> PUBLISH (QoS 1) -> PUBACK.
class MqttManager : public ITransport {
public:
    MqttManager(
        std::string host,
        int port,
        std::string topic,
        std::string client_id = "",
        int keep_alive_seconds = 60,
        int timeout_seconds = 3
    );

    const char* name() const noexcept override { return "mqtt"; }

    bool send_and_wait_ack(const Message& message) override;

private:
    std::string host_;
    int port_;
    std::string topic_;
    std::string client_id_;
    int keep_alive_seconds_;
    int timeout_seconds_;
};
