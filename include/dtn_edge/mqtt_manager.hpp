#pragma once

#include "dtn_edge/config.hpp"
#include "dtn_edge/transport.hpp"

#include <string>

// Transport MQTT 3.1.1 minimal (sans dependance externe au broker).
// Pour chaque message : CONNECT -> CONNACK -> PUBLISH (QoS 1) -> PUBACK.
// TLS est assure par OpenSSL lorsque mqtt.tls.enabled est vrai.
class MqttManager : public ITransport {
public:
    // Historical constructor kept for the transport tests and simple callers.
    MqttManager(
        std::string host,
        int port,
        std::string topic,
        std::string client_id = "",
        int keep_alive_seconds = 60,
        int timeout_seconds = 3
    );

    // Configuration-driven constructor used by the daemon.
    explicit MqttManager(const dtn::MqttConfig& config);

    const char* name() const noexcept override { return "mqtt"; }

    bool send_and_wait_ack(const Message& message) override;

private:
    dtn::MqttConfig config_;
};
