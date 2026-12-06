#include "dtn_edge/mqtt_manager.hpp"

#include <sys/socket.h>
#include <sys/time.h>
#include <netdb.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace {

// Types de paquets MQTT 3.1.1 utilises ici.
constexpr uint8_t kConnect = 0x10;
constexpr uint8_t kConnack = 0x20;
constexpr uint8_t kPublishQos1 = 0x32;
constexpr uint8_t kPuback = 0x40;
constexpr uint8_t kDisconnect = 0xE0;

// Taille maximale du "remaining length" sur 4 octets MQTT.
constexpr std::size_t kMaxRemainingLength = 268435455;

std::string make_client_id() {
    std::random_device rd;
    std::mt19937_64 gen((static_cast<std::uint64_t>(rd()) << 32) ^ rd());
    std::uniform_int_distribution<std::uint64_t> dist;

    std::ostringstream out;
    out << "dtn-edge-" << std::hex << dist(gen);
    return out.str();
}

uint16_t make_packet_id() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<int> dist(1, 65535);
    return static_cast<uint16_t>(dist(gen));
}

void append_u16(std::string& out, uint16_t value) {
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
}

void append_string(std::string& out, const std::string& value) {
    if (value.size() > 0xFFFF) {
        throw std::invalid_argument("MQTT : chaine trop longue");
    }
    append_u16(out, static_cast<uint16_t>(value.size()));
    out += value;
}

void append_remaining_length(std::string& out, std::size_t length) {
    do {
        uint8_t byte = static_cast<uint8_t>(length % 128);
        length /= 128;
        if (length > 0) {
            byte |= 0x80;
        }
        out.push_back(static_cast<char>(byte));
    } while (length > 0);
}

std::string build_connect(const std::string& client_id, int keep_alive_seconds) {
    std::string body;

    // Variable header : nom du protocole, niveau 3.1.1, clean session, keep-alive.
    append_string(body, "MQTT");
    body.push_back(static_cast<char>(0x04));
    body.push_back(static_cast<char>(0x02));
    append_u16(body, static_cast<uint16_t>(keep_alive_seconds));

    // Payload : identifiant du client.
    append_string(body, client_id);

    std::string packet;
    packet.push_back(static_cast<char>(kConnect));
    append_remaining_length(packet, body.size());
    packet += body;
    return packet;
}

std::string build_publish(const std::string& topic,
                          uint16_t packet_id,
                          const std::string& payload) {
    std::string body;
    append_string(body, topic);
    append_u16(body, packet_id);
    body += payload;

    std::string packet;
    packet.push_back(static_cast<char>(kPublishQos1));
    append_remaining_length(packet, body.size());
    packet += body;
    return packet;
}

bool send_all(int fd, const char* data, std::size_t length) {
    std::size_t sent = 0;

    while (sent < length) {
        ssize_t n = ::send(fd, data + sent, length - sent, MSG_NOSIGNAL);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }

        sent += static_cast<std::size_t>(n);
    }

    return true;
}

bool read_exact(int fd, char* buffer, std::size_t length) {
    std::size_t got = 0;

    while (got < length) {
        ssize_t n = ::recv(fd, buffer + got, length - got, 0);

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

// Lit un paquet MQTT complet : octet de type + remaining length + corps.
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
    if (remaining > 0 && !read_exact(fd, &body[0], remaining)) {
        return false;
    }

    return true;
}

int tcp_connect(const std::string& host, int port, int timeout_seconds) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* results = nullptr;
    const std::string port_string = std::to_string(port);

    if (getaddrinfo(host.c_str(), port_string.c_str(), &hints, &results) != 0) {
        return -1;
    }

    int sock = -1;

    for (addrinfo* p = results; p != nullptr; p = p->ai_next) {
        sock = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (sock == -1) {
            continue;
        }

        if (::connect(sock, p->ai_addr, p->ai_addrlen) == 0) {
            break;
        }

        ::close(sock);
        sock = -1;
    }

    freeaddrinfo(results);

    if (sock == -1) {
        return -1;
    }

    timeval timeout{};
    timeout.tv_sec = timeout_seconds;
    timeout.tv_usec = 0;

    ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    return sock;
}

} // namespace

MqttManager::MqttManager(
    std::string host,
    int port,
    std::string topic,
    std::string client_id,
    int keep_alive_seconds,
    int timeout_seconds
)
    : host_(std::move(host)),
      port_(port),
      topic_(std::move(topic)),
      client_id_(std::move(client_id)),
      keep_alive_seconds_(keep_alive_seconds),
      timeout_seconds_(timeout_seconds)
{
    if (port_ < 1 || port_ > 65535) {
        throw std::invalid_argument("Port MQTT invalide");
    }
    if (timeout_seconds_ <= 0) {
        throw std::invalid_argument("Timeout MQTT invalide");
    }
    if (keep_alive_seconds_ <= 0) {
        throw std::invalid_argument("Keep-alive MQTT invalide");
    }
    if (topic_.empty() || topic_.size() > 0xFFFF) {
        throw std::invalid_argument("Topic MQTT invalide");
    }
    if (topic_.find_first_of("+#") != std::string::npos) {
        throw std::invalid_argument("' + ' et '#' interdits dans un PUBLISH");
    }
    if (client_id_.empty()) {
        client_id_ = make_client_id();
    }
    if (client_id_.size() > 0xFFFF) {
        throw std::invalid_argument("Client id MQTT trop long");
    }
}

bool MqttManager::send_and_wait_ack(const Message& message) {
    if (message.payload.size() > kMaxRemainingLength) {
        std::cerr << "[MQTT] Message trop grand" << std::endl;
        return false;
    }

    const int sock = tcp_connect(host_, port_, timeout_seconds_);
    if (sock == -1) {
        std::cerr << "[MQTT] Connexion impossible a "
                  << host_ << ":" << port_ << std::endl;
        return false;
    }

    bool ok = false;
    uint8_t type = 0;
    std::string body;

    do {
        // 1. CONNECT puis CONNACK (code retour 0 = accepte).
        const std::string connect_packet =
            build_connect(client_id_, keep_alive_seconds_);

        if (!send_all(sock, connect_packet.data(), connect_packet.size())) {
            std::cerr << "[MQTT] Erreur envoi CONNECT" << std::endl;
            break;
        }

        if (!read_packet(sock, type, body) || type != kConnack || body.size() < 2) {
            std::cerr << "[MQTT] CONNACK absent ou invalide" << std::endl;
            break;
        }

        if (static_cast<uint8_t>(body[1]) != 0x00) {
            std::cerr << "[MQTT] Connexion refusee, code "
                      << static_cast<int>(static_cast<uint8_t>(body[1]))
                      << std::endl;
            break;
        }

        // 2. PUBLISH QoS 1 puis PUBACK avec le meme packet id.
        const uint16_t packet_id = make_packet_id();
        const std::string publish_packet =
            build_publish(topic_, packet_id, message.payload);

        if (!send_all(sock, publish_packet.data(), publish_packet.size())) {
            std::cerr << "[MQTT] Erreur envoi PUBLISH" << std::endl;
            break;
        }

        if (!read_packet(sock, type, body) || type != kPuback || body.size() < 2) {
            std::cerr << "[MQTT] PUBACK absent ou invalide" << std::endl;
            break;
        }

        const uint16_t ack_id =
            static_cast<uint16_t>(
                (static_cast<uint16_t>(static_cast<uint8_t>(body[0])) << 8)
                | static_cast<uint8_t>(body[1])
            );

        if (ack_id != packet_id) {
            std::cerr << "[MQTT] PUBACK avec un packet id incorrect" << std::endl;
            break;
        }

        ok = true;
    } while (false);

    if (ok) {
        const char disconnect[] = { static_cast<char>(kDisconnect), 0x00 };
        send_all(sock, disconnect, sizeof(disconnect));
    }

    ::close(sock);

    if (ok) {
        std::cout << "[MQTT] PUBACK recu pour le message "
                  << message.id << std::endl;
    }

    return ok;
}
