#include "dtn_edge/mqtt_manager.hpp"
#include "dtn_edge/log.hpp"

#include <sys/socket.h>
#include <sys/time.h>
#include <netdb.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstring>
#include <memory>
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

// Bound the memory a broker (or a spoofed broker) can make us allocate while
// reading a reply. Our own PUBLISH payloads are capped far below this.
constexpr std::size_t kMaxInboundPacket = 16 * 1024 * 1024;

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

std::string build_connect(const dtn::MqttConfig& config) {
    std::string body;

    // Variable header : nom du protocole, niveau 3.1.1, flags, keep-alive.
    append_string(body, "MQTT");
    body.push_back(static_cast<char>(0x04));

    uint8_t flags = 0x02; // clean session
    if (!config.username.empty()) {
        flags |= 0x80;
    }
    if (!config.password.empty()) {
        flags |= 0x40;
    }
    body.push_back(static_cast<char>(flags));
    append_u16(body, static_cast<uint16_t>(config.keep_alive_seconds));

    // Payload : client id, puis username, puis password si presents.
    append_string(body, config.client_id);
    if (!config.username.empty()) {
        append_string(body, config.username);
    }
    if (!config.password.empty()) {
        append_string(body, config.password);
    }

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

// ---------------------------------------------------------------------------
// Byte streams: plain TCP or TLS. The MQTT packet framing is identical.
// ---------------------------------------------------------------------------

class Stream {
public:
    virtual ~Stream() = default;
    virtual bool send_all(const char* data, std::size_t length) = 0;
    virtual bool read_exact(char* data, std::size_t length) = 0;
};

class PlainStream : public Stream {
public:
    explicit PlainStream(int fd) : fd_(fd) {}

    bool send_all(const char* data, std::size_t length) override {
        std::size_t sent = 0;
        while (sent < length) {
            const ssize_t n = ::send(fd_, data + sent, length - sent,
                                     MSG_NOSIGNAL);
            if (n > 0) {
                sent += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        return true;
    }

    bool read_exact(char* data, std::size_t length) override {
        std::size_t got = 0;
        while (got < length) {
            const ssize_t n = ::recv(fd_, data + got, length - got, 0);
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

private:
    int fd_;
};

class TlsStream : public Stream {
public:
    TlsStream(SSL_CTX* ctx, SSL* ssl, int timeout_seconds)
        : ctx_(ctx), ssl_(ssl), timeout_seconds_(timeout_seconds) {}

    ~TlsStream() override {
        if (ssl_ != nullptr) {
            SSL_shutdown(ssl_);
            SSL_free(ssl_);
        }
        if (ctx_ != nullptr) {
            SSL_CTX_free(ctx_);
        }
    }

    bool send_all(const char* data, std::size_t length) override {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::seconds(timeout_seconds_);
        std::size_t sent = 0;

        while (sent < length) {
            const int n = SSL_write(
                ssl_, data + sent, static_cast<int>(length - sent)
            );
            if (n > 0) {
                sent += static_cast<std::size_t>(n);
                continue;
            }

            const int error = SSL_get_error(ssl_, n);
            if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    return false;
                }
                continue;
            }
            return false;
        }
        return true;
    }

    bool read_exact(char* data, std::size_t length) override {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::seconds(timeout_seconds_);
        std::size_t got = 0;

        while (got < length) {
            const int n = SSL_read(
                ssl_, data + got, static_cast<int>(length - got)
            );
            if (n > 0) {
                got += static_cast<std::size_t>(n);
                continue;
            }

            const int error = SSL_get_error(ssl_, n);
            if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    return false;
                }
                continue;
            }
            return false;
        }
        return true;
    }

private:
    SSL_CTX* ctx_;
    SSL* ssl_;
    int timeout_seconds_;
};

int tcp_connect(const std::string& host, int port, int timeout_seconds) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* results = nullptr;
    const std::string port_string = std::to_string(port);

    if (getaddrinfo(host.c_str(), port_string.c_str(), &hints, &results) != 0) {
        return -1;
    }

    const long long timeout_ms_ll =
        static_cast<long long>(timeout_seconds) * 1000LL;
    const int timeout_ms = timeout_ms_ll > INT_MAX
        ? INT_MAX
        : static_cast<int>(timeout_ms_ll);

    int connected = -1;

    for (addrinfo* p = results; p != nullptr; p = p->ai_next) {
        // Connexion non bloquante : un broker blackhole ne doit pas retenir le
        // thread de forwarding pendant le timeout TCP du noyau.
        const int sock = ::socket(
            p->ai_family,
            p->ai_socktype | SOCK_NONBLOCK,
            p->ai_protocol
        );
        if (sock == -1) {
            continue;
        }

        if (::connect(sock, p->ai_addr, p->ai_addrlen) == 0) {
            connected = sock;
            break;
        }

        if (errno != EINPROGRESS) {
            ::close(sock);
            continue;
        }

        pollfd pfd{sock, POLLOUT, 0};
        int rc = 0;
        do {
            rc = ::poll(&pfd, 1, timeout_ms);
        } while (rc < 0 && errno == EINTR);

        if (rc <= 0) {
            ::close(sock);
            continue;
        }

        int socket_error = 0;
        socklen_t length = sizeof(socket_error);
        if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, &socket_error, &length) < 0
            || socket_error != 0) {
            ::close(sock);
            continue;
        }

        connected = sock;
        break;
    }

    freeaddrinfo(results);

    if (connected == -1) {
        return -1;
    }

    const int flags = ::fcntl(connected, F_GETFL, 0);
    if (flags < 0 || ::fcntl(connected, F_SETFL, flags & ~O_NONBLOCK) < 0) {
        ::close(connected);
        return -1;
    }

    timeval timeout{};
    timeout.tv_sec = timeout_seconds;
    timeout.tv_usec = 0;
    ::setsockopt(connected, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(connected, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    return connected;
}

std::string openssl_error() {
    const unsigned long code = ERR_get_error();
    if (code == 0) {
        return "unknown TLS error";
    }
    char buffer[256];
    ERR_error_string_n(code, buffer, sizeof(buffer));
    return buffer;
}

// Returns a TLS stream or nullptr. The underlying fd is owned by the caller.
std::unique_ptr<Stream> tls_wrap(int fd,
                                 const std::string& host,
                                 const dtn::MqttConfig& config) {
    ERR_clear_error();

    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (ctx == nullptr) {
        dtn::Logger::error("mqtt", "SSL_CTX_new failed: " + openssl_error());
        return nullptr;
    }

    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);

    if (!config.tls.ca_file.empty()) {
        if (SSL_CTX_load_verify_locations(ctx, config.tls.ca_file.c_str(),
                                          nullptr) != 1) {
            dtn::Logger::error(
                "mqtt",
                "cannot load CA file " + config.tls.ca_file + ": " +
                openssl_error()
            );
            SSL_CTX_free(ctx);
            return nullptr;
        }
    }
    else if (SSL_CTX_set_default_verify_paths(ctx) != 1) {
        dtn::Logger::warn("mqtt", "cannot load system CA store");
    }

    if (!config.tls.cert_file.empty()) {
        if (SSL_CTX_use_certificate_chain_file(
                ctx, config.tls.cert_file.c_str()) != 1 ||
            SSL_CTX_use_PrivateKey_file(
                ctx, config.tls.key_file.c_str(), SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_check_private_key(ctx) != 1) {
            dtn::Logger::error(
                "mqtt",
                "cannot load TLS client certificate/key: " + openssl_error()
            );
            SSL_CTX_free(ctx);
            return nullptr;
        }
    }

    SSL* ssl = SSL_new(ctx);
    if (ssl == nullptr) {
        dtn::Logger::error("mqtt", "SSL_new failed: " + openssl_error());
        SSL_CTX_free(ctx);
        return nullptr;
    }

    SSL_set_fd(ssl, fd);
    SSL_set_connect_state(ssl);
    // Do not wait for the peer's close_notify in the destructor: a blocked
    // TLS shutdown must never delay daemon termination on SIGTERM.
    SSL_set_quiet_shutdown(ssl, 1);

    if (SSL_set_tlsext_host_name(ssl, host.c_str()) != 1) {
        dtn::Logger::warn("mqtt", "cannot set TLS SNI hostname");
    }

    if (config.tls.verify_hostname) {
        if (SSL_set1_host(ssl, host.c_str()) != 1) {
            dtn::Logger::error("mqtt", "cannot configure TLS hostname check");
            SSL_free(ssl);
            SSL_CTX_free(ctx);
            return nullptr;
        }
    }

    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::seconds(config.timeout_seconds);

    while (true) {
        const int rc = SSL_connect(ssl);
        if (rc == 1) {
            break;
        }

        const int error = SSL_get_error(ssl, rc);
        if ((error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) &&
            std::chrono::steady_clock::now() < deadline) {
            continue;
        }

        dtn::Logger::error("mqtt", "TLS handshake failed: " + openssl_error());
        SSL_free(ssl);
        SSL_CTX_free(ctx);
        return nullptr;
    }

    if (SSL_get_verify_result(ssl) != X509_V_OK) {
        dtn::Logger::error(
            "mqtt",
            std::string("TLS certificate verification failed: ") +
            X509_verify_cert_error_string(SSL_get_verify_result(ssl))
        );
        SSL_free(ssl);
        SSL_CTX_free(ctx);
        return nullptr;
    }

    return std::unique_ptr<Stream>(
        new TlsStream(ctx, ssl, config.timeout_seconds)
    );
}

// Lit un paquet MQTT complet : octet de type + remaining length + corps.
bool read_packet(Stream& stream, uint8_t& type, std::string& body) {
    char header = 0;
    if (!stream.read_exact(&header, 1)) {
        return false;
    }
    type = static_cast<uint8_t>(header);

    std::size_t remaining = 0;
    std::size_t multiplier = 1;
    bool complete = false;

    for (int i = 0; i < 4; ++i) {
        char encoded = 0;
        if (!stream.read_exact(&encoded, 1)) {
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

    if (remaining > kMaxInboundPacket) {
        return false;
    }

    body.assign(remaining, '\0');
    if (remaining > 0 && !stream.read_exact(&body[0], remaining)) {
        return false;
    }

    return true;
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
{
    config_.host = std::move(host);
    config_.port = port;
    config_.topic = std::move(topic);
    config_.client_id = std::move(client_id);
    config_.keep_alive_seconds = keep_alive_seconds;
    config_.timeout_seconds = timeout_seconds;
    config_.enabled = true;

    if (config_.client_id.empty()) {
        config_.client_id = make_client_id();
    }
    if (config_.port < 1 || config_.port > 65535) {
        throw std::invalid_argument("Port MQTT invalide");
    }
    if (config_.timeout_seconds <= 0) {
        throw std::invalid_argument("Timeout MQTT invalide");
    }
    if (config_.keep_alive_seconds <= 0) {
        throw std::invalid_argument("Keep-alive MQTT invalide");
    }
    if (config_.topic.empty() || config_.topic.size() > 0xFFFF) {
        throw std::invalid_argument("Topic MQTT invalide");
    }
    if (config_.topic.find_first_of("+#") != std::string::npos) {
        throw std::invalid_argument("' + ' et '#' interdits dans un PUBLISH");
    }
    if (config_.client_id.size() > 0xFFFF) {
        throw std::invalid_argument("Client id MQTT trop long");
    }
}

MqttManager::MqttManager(const dtn::MqttConfig& config)
    : config_(config)
{
    if (config_.client_id.empty()) {
        config_.client_id = make_client_id();
    }
    if (config_.port < 1 || config_.port > 65535) {
        throw std::invalid_argument("Port MQTT invalide");
    }
    if (config_.timeout_seconds <= 0) {
        throw std::invalid_argument("Timeout MQTT invalide");
    }
    if (config_.keep_alive_seconds <= 0) {
        throw std::invalid_argument("Keep-alive MQTT invalide");
    }
    if (config_.topic.empty() || config_.topic.size() > 0xFFFF) {
        throw std::invalid_argument("Topic MQTT invalide");
    }
    if (config_.topic.find_first_of("+#") != std::string::npos) {
        throw std::invalid_argument("' + ' et '#' interdits dans un PUBLISH");
    }
    if (config_.client_id.size() > 0xFFFF) {
        throw std::invalid_argument("Client id MQTT trop long");
    }
    if (!config_.password.empty() && config_.username.empty()) {
        throw std::invalid_argument("MQTT password requires a username");
    }
}

bool MqttManager::send_and_wait_ack(const Message& message) {
    if (message.payload.size() > kMaxRemainingLength) {
        dtn::Logger::warn("mqtt", "message too large for MQTT");
        return false;
    }

    const int sock = tcp_connect(config_.host, config_.port,
                                 config_.timeout_seconds);
    if (sock == -1) {
        dtn::Logger::warn(
            "mqtt",
            "connection failed to " + config_.host + ":" +
            std::to_string(config_.port)
        );
        return false;
    }

    std::unique_ptr<Stream> stream;
    if (config_.tls.enabled) {
        stream = tls_wrap(sock, config_.host, config_);
        if (!stream) {
            ::close(sock);
            return false;
        }
    }
    else {
        stream.reset(new PlainStream(sock));
    }

    bool ok = false;
    uint8_t type = 0;
    std::string body;

    do {
        // 1. CONNECT puis CONNACK (code retour 0 = accepte).
        const std::string connect_packet = build_connect(config_);

        if (!stream->send_all(connect_packet.data(), connect_packet.size())) {
            dtn::Logger::warn("mqtt", "failed to send CONNECT");
            break;
        }

        if (!read_packet(*stream, type, body) || type != kConnack ||
            body.size() < 2) {
            dtn::Logger::warn("mqtt", "missing or invalid CONNACK");
            break;
        }

        if (static_cast<uint8_t>(body[1]) != 0x00) {
            dtn::Logger::warn(
                "mqtt",
                "broker refused connection with code " +
                std::to_string(static_cast<int>(static_cast<uint8_t>(body[1])))
            );
            break;
        }

        // 2. PUBLISH QoS 1 puis PUBACK avec le meme packet id.
        const uint16_t packet_id = make_packet_id();
        const std::string publish_packet =
            build_publish(config_.topic, packet_id, message.payload);

        if (!stream->send_all(publish_packet.data(), publish_packet.size())) {
            dtn::Logger::warn("mqtt", "failed to send PUBLISH");
            break;
        }

        if (!read_packet(*stream, type, body) || type != kPuback ||
            body.size() < 2) {
            dtn::Logger::warn("mqtt", "missing or invalid PUBACK");
            break;
        }

        const uint16_t ack_id = static_cast<uint16_t>(
            (static_cast<uint16_t>(static_cast<uint8_t>(body[0])) << 8)
            | static_cast<uint8_t>(body[1])
        );

        if (ack_id != packet_id) {
            dtn::Logger::warn("mqtt", "PUBACK with wrong packet id");
            break;
        }

        ok = true;
    } while (false);

    if (ok) {
        const char disconnect[] = { static_cast<char>(kDisconnect), 0x00 };
        stream->send_all(disconnect, sizeof(disconnect));
    }

    // TlsStream must be destroyed before the fd is closed.
    stream.reset();
    ::close(sock);

    if (ok) {
        dtn::Logger::debug("mqtt", "PUBACK received for " + message.id);
    }

    return ok;
}
