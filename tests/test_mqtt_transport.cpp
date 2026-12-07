// Test d'integration du transport MQTT brut (MqttManager) et du repli.
// Un faux broker MQTT 3.1.1 tourne dans un thread.

#include "dtn_edge/message.hpp"
#include "dtn_edge/mqtt_manager.hpp"
#include "dtn_edge/transport.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

namespace {

int open_server(int& port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    int opt = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }

    socklen_t length = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &length) < 0) {
        ::close(fd);
        return -1;
    }
    port = ntohs(addr.sin_port);

    if (::listen(fd, 4) < 0) {
        ::close(fd);
        return -1;
    }

    return fd;
}

bool read_exact(int fd, char* buffer, std::size_t length) {
    std::size_t got = 0;
    while (got < length) {
        const ssize_t n = ::recv(fd, buffer + got, length - got, 0);
        if (n > 0) {
            got += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

bool read_packet(int fd, uint8_t& type, std::string& body) {
    char header = 0;
    if (!read_exact(fd, &header, 1)) {
        return false;
    }
    type = static_cast<uint8_t>(header);

    std::size_t remaining = 0;
    std::size_t multiplier = 1;
    bool complete = false;

    for (int i = 0; i < 4; ++i) {
        char encoded = 0;
        if (!read_exact(fd, &encoded, 1)) {
            return false;
        }
        const uint8_t byte = static_cast<uint8_t>(encoded);
        remaining += static_cast<std::size_t>(byte & 0x7F) * multiplier;
        if ((byte & 0x80) == 0) {
            complete = true;
            break;
        }
        multiplier *= 128;
    }

    if (!complete) {
        return false;
    }

    body.assign(remaining, '\0');
    return remaining == 0 || read_exact(fd, &body[0], remaining);
}

struct Received {
    std::string topic;
    std::string payload;
};

void serve_one(int server, Received* received) {
    const int client = ::accept(server, nullptr, nullptr);
    if (client < 0) {
        return;
    }

    while (true) {
        uint8_t type = 0;
        std::string body;

        if (!read_packet(client, type, body)) {
            break;
        }

        if (type == 0x10) { // CONNECT -> CONNACK accepte
            const char connack[] = { 0x20, 0x02, 0x00, 0x00 };
            ::send(client, connack, sizeof(connack), MSG_NOSIGNAL);
        }
        else if (type == 0x32) { // PUBLISH QoS1 -> PUBACK
            if (body.size() >= 2) {
                const std::size_t topic_length =
                    (static_cast<std::size_t>(static_cast<uint8_t>(body[0])) << 8)
                    | static_cast<uint8_t>(body[1]);
                const std::size_t offset = 2 + topic_length;

                if (body.size() >= offset + 2) {
                    received->topic = body.substr(2, topic_length);
                    received->payload = body.substr(offset + 2);

                    std::string puback;
                    puback.push_back(static_cast<char>(0x40));
                    puback.push_back(static_cast<char>(0x02));
                    puback += body.substr(offset, 2);
                    ::send(client, puback.data(), puback.size(), MSG_NOSIGNAL);
                }
            }
        }
        else if (type == 0xE0) { // DISCONNECT
            break;
        }
    }

    ::close(client);
}

Message make_message() {
    Message message;
    message.id = "mqtt-1";
    message.created_at = "2026-12-06T00:00:00Z";
    message.payload = "temperature=21.5";
    return message;
}

bool test_success() {
    int port = 0;
    const int server = open_server(port);
    if (server < 0) {
        return false;
    }

    Received received;
    std::thread broker([server, &received]() {
        serve_one(server, &received);
        ::close(server);
    });

    MqttManager manager("127.0.0.1", port, "dtn/edge/messages", "test-client", 60, 2);
    const bool ok = manager.send_and_wait_ack(make_message());

    broker.join();

    return ok
        && received.topic == "dtn/edge/messages"
        && received.payload == "temperature=21.5";
}

bool test_fallback() {
    int port = 0;
    const int server = open_server(port);
    if (server < 0) {
        return false;
    }

    Received received;
    std::thread broker([server, &received]() {
        serve_one(server, &received);
        ::close(server);
    });

    TransportManager transports;

    // Premier transport : port ferme -> echec.
    transports.add(std::make_shared<MqttManager>(
        "127.0.0.1", 1, "dtn/edge/messages", "failing", 60, 1
    ));

    // Second transport : faux broker -> succes apres repli.
    transports.add(std::make_shared<MqttManager>(
        "127.0.0.1", port, "dtn/edge/messages", "working", 60, 2
    ));

    const std::string used = transports.send(make_message());
    broker.join();

    return used == "mqtt" && received.payload == "temperature=21.5";
}

bool test_unreachable() {
    MqttManager manager("127.0.0.1", 1, "dtn/edge/messages", "nobody", 60, 1);
    return !manager.send_and_wait_ack(make_message());
}

bool test_connect_timeout() {
    // 192.0.2.0/24 is reserved for documentation (RFC 5737) and should be
    // blackholed. The connection attempt must be bounded by the 1 s timeout,
    // not the kernel's multi-minute TCP timeout.
    MqttManager manager("192.0.2.1", 9, "dtn/edge/messages", "timeout", 60, 1);

    const auto started = std::chrono::steady_clock::now();
    const bool ok = manager.send_and_wait_ack(make_message());
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started
    ).count();

    if (ok) {
        std::cerr << "FAIL: blackholed broker reported success" << std::endl;
        return false;
    }
    if (elapsed > 5000) {
        std::cerr << "FAIL: connect was not bounded (" << elapsed << " ms)"
                  << std::endl;
        return false;
    }
    return true;
}

} // namespace

int main() {
    if (!test_success()) {
        std::cerr << "FAIL: publication MQTT" << std::endl;
        return 1;
    }
    if (!test_fallback()) {
        std::cerr << "FAIL: repli vers le transport suivant" << std::endl;
        return 1;
    }
    if (!test_unreachable()) {
        std::cerr << "FAIL: broker injoignable accepte" << std::endl;
        return 1;
    }
    if (!test_connect_timeout()) {
        std::cerr << "FAIL: timeout de connexion MQTT" << std::endl;
        return 1;
    }

    std::cout << "test_mqtt_transport: OK" << std::endl;
    return 0;
}
