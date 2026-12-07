#include "dtn_edge/network_manager.hpp"
#include "dtn_edge/log.hpp"
#include "dtn_edge/message_manager.hpp"

#include <sys/socket.h>
#include <sys/time.h>
#include <netdb.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

// Bounded, non-blocking connect. A black-holed collector must not hold the
// forwarding thread for the kernel's multi-minute TCP timeout.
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

    for (addrinfo* entry = results; entry != nullptr; entry = entry->ai_next) {
        const int sock = ::socket(
            entry->ai_family,
            entry->ai_socktype | SOCK_NONBLOCK,
            entry->ai_protocol
        );
        if (sock == -1) {
            continue;
        }

        if (::connect(sock, entry->ai_addr, entry->ai_addrlen) == 0) {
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

} // namespace

NetworkManager::NetworkManager(
    std::string host,
    int port,
    int timeout_seconds
)
{
    config_.host = std::move(host);
    config_.port = port;
    config_.timeout_seconds = timeout_seconds;
    config_.enabled = true;

    if (config_.port < 1 || config_.port > 65535) {
        throw std::invalid_argument("Port TCP invalide");
    }
    if (config_.timeout_seconds <= 0) {
        throw std::invalid_argument("Timeout invalide");
    }
}

NetworkManager::NetworkManager(const dtn::TcpConfig& config)
    : config_(config)
{
    if (config_.port < 1 || config_.port > 65535) {
        throw std::invalid_argument("Port TCP invalide");
    }
    if (config_.timeout_seconds <= 0) {
        throw std::invalid_argument("Timeout invalide");
    }
}

bool NetworkManager::send_and_wait_ack(const Message& message)
{
    const int sock = tcp_connect(config_.host, config_.port,
                                 config_.timeout_seconds);
    if (sock == -1) {
        dtn::Logger::warn(
            "tcp",
            "connection failed to " + config_.host + ":" +
            std::to_string(config_.port)
        );
        return false;
    }

    // 1. Convertir le message en JSON
    const std::string data = MessageManager::to_json(message) + "\n";

    // 2. Envoyer toutes les donnees
    std::size_t total_sent = 0;
    while (total_sent < data.size()) {
        const ssize_t sent = ::send(
            sock,
            data.data() + total_sent,
            data.size() - total_sent,
            MSG_NOSIGNAL
        );

        if (sent <= 0) {
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            dtn::Logger::warn("tcp", "send failed");
            ::close(sock);
            return false;
        }

        total_sent += static_cast<std::size_t>(sent);
    }

    // 3. Lire la reponse jusqu'au retour a la ligne (bornee).
    std::string response;
    char buffer[128];
    bool newline_found = false;

    while (response.size() < 256) {
        const ssize_t received = ::recv(sock, buffer, sizeof(buffer), 0);

        if (received <= 0) {
            break;
        }

        for (ssize_t i = 0; i < received; ++i) {
            if (buffer[i] == '\n') {
                newline_found = true;
                break;
            }
            response += buffer[i];
        }

        if (newline_found) {
            break;
        }
    }

    ::close(sock);

    // 4. Verifier l'ACK et son identifiant
    const std::string expected_ack = "ACK " + message.id;

    if (newline_found && response == expected_ack) {
        dtn::Logger::debug("tcp", "ACK confirmed for " + message.id);
        return true;
    }

    dtn::Logger::warn("tcp", "missing or invalid ACK for " + message.id);
    return false;
}
