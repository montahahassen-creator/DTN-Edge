// Test d'integration du transport TCP brut (NetworkManager).
// Un faux serveur tourne dans un thread et repond "ACK <id>".

#include "dtn_edge/message.hpp"
#include "dtn_edge/network_manager.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <iostream>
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

    if (::listen(fd, 1) < 0) {
        ::close(fd);
        return -1;
    }

    return fd;
}

std::string extract_id(const std::string& json) {
    const std::string key = "\"id\":\"";
    const std::size_t start = json.find(key);
    if (start == std::string::npos) {
        return {};
    }
    const std::size_t value_start = start + key.size();
    const std::size_t end = json.find('"', value_start);
    if (end == std::string::npos) {
        return {};
    }
    return json.substr(value_start, end - value_start);
}

// Repond "ACK <id>\n" si ack est vrai, sinon "ERR\n".
bool run_case(bool ack) {
    int port = 0;
    const int server = open_server(port);
    if (server < 0) {
        std::cerr << "impossible de demarrer le serveur de test" << std::endl;
        return false;
    }

    std::thread server_thread([server, ack]() {
        const int client = ::accept(server, nullptr, nullptr);
        if (client >= 0) {
            // Lire jusqu'au '\n' : un message TCP peut arriver en plusieurs
            // segments meme sur loopback.
            std::string request;
            char buffer[512];

            while (request.size() < 4096) {
                const ssize_t n = ::recv(client, buffer, sizeof(buffer), 0);
                if (n <= 0) {
                    break;
                }
                request.append(buffer, static_cast<std::size_t>(n));
                if (request.find('\n') != std::string::npos) {
                    break;
                }
            }

            std::string reply = "ERR\n";
            if (ack) {
                reply = "ACK " + extract_id(request) + "\n";
            }

            ::send(client, reply.data(), reply.size(), MSG_NOSIGNAL);
            ::close(client);
        }
        ::close(server);
    });

    Message message;
    message.id = ack ? "tcp-ack" : "tcp-nack";
    message.created_at = "2026-12-06T00:00:00Z";
    message.payload = "hello tcp";

    NetworkManager network("127.0.0.1", port, 2);
    const bool result = network.send_and_wait_ack(message);

    server_thread.join();
    return result == ack;
}

} // namespace

int main() {
    if (!run_case(true)) {
        std::cerr << "FAIL: ACK valide non accepte" << std::endl;
        return 1;
    }
    if (!run_case(false)) {
        std::cerr << "FAIL: ACK invalide accepte" << std::endl;
        return 1;
    }

    std::cout << "test_tcp_transport: OK" << std::endl;
    return 0;
}
