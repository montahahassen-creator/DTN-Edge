// Test d'integration du transport HTTP (HttpManager).
// Un faux serveur HTTP repond un JSON {"status":"ACK","id":"..."}.

#include "dtn_edge/http_manager.hpp"
#include "dtn_edge/message.hpp"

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

std::size_t parse_content_length(const std::string& headers) {
    const std::string key = "Content-Length:";
    std::size_t pos = headers.find(key);
    if (pos == std::string::npos) {
        return 0;
    }
    pos += key.size();
    while (pos < headers.size() && (headers[pos] == ' ' || headers[pos] == '\t')) {
        ++pos;
    }
    std::size_t value = 0;
    while (pos < headers.size() && headers[pos] >= '0' && headers[pos] <= '9') {
        value = value * 10 + static_cast<std::size_t>(headers[pos] - '0');
        ++pos;
    }
    return value;
}

void serve_one(int server, int status, std::string* body_out) {
    const int client = ::accept(server, nullptr, nullptr);
    if (client < 0) {
        return;
    }

    std::string data;
    char buffer[1024];
    std::size_t header_end = std::string::npos;
    std::size_t content_length = 0;

    while (true) {
        const ssize_t n = ::recv(client, buffer, sizeof(buffer), 0);
        if (n <= 0) {
            break;
        }
        data.append(buffer, static_cast<std::size_t>(n));

        if (header_end == std::string::npos) {
            header_end = data.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                content_length = parse_content_length(data.substr(0, header_end));
            }
        }

        if (header_end != std::string::npos) {
            const std::size_t body_start = header_end + 4;
            if (data.size() - body_start >= content_length) {
                break;
            }
        }
    }

    const std::string body = (header_end == std::string::npos)
        ? std::string{}
        : data.substr(header_end + 4, content_length);

    if (body_out != nullptr) {
        *body_out = body;
    }

    std::string json = "{\"status\":\"NO\"}";
    std::string status_line = "HTTP/1.1 500 Internal Server Error\r\n";

    if (status == 200) {
        json = "{\"status\":\"ACK\",\"id\":\"" + extract_id(body) + "\"}";
        status_line = "HTTP/1.1 200 OK\r\n";
    }

    std::string response = status_line;
    response += "Content-Type: application/json\r\n";
    response += "Content-Length: " + std::to_string(json.size()) + "\r\n";
    response += "Connection: close\r\n\r\n";
    response += json;

    ::send(client, response.data(), response.size(), MSG_NOSIGNAL);
    ::close(client);
}

bool run_case(int response_status) {
    int port = 0;
    const int server = open_server(port);
    if (server < 0) {
        std::cerr << "impossible de demarrer le serveur HTTP de test" << std::endl;
        return false;
    }

    std::string received_body;
    std::thread http_server([server, response_status, &received_body]() {
        serve_one(server, response_status, &received_body);
        ::close(server);
    });

    Message message;
    message.id = "http-123";
    message.created_at = "2026-12-06T00:00:00Z";
    message.payload = "hello http";

    HttpManager http("127.0.0.1", port, "/messages", 2);
    const bool ok = http.send_and_wait_ack(message);
    http_server.join();

    const bool body_ok = received_body.find("\"id\":\"http-123\"") != std::string::npos;
    return response_status == 200 ? (ok && body_ok) : !ok;
}

} // namespace

int main() {
    if (!run_case(200)) {
        std::cerr << "FAIL: ACK HTTP valide non accepte" << std::endl;
        return 1;
    }
    if (!run_case(500)) {
        std::cerr << "FAIL: erreur HTTP acceptee" << std::endl;
        return 1;
    }

    std::cout << "test_http_transport: OK" << std::endl;
    return 0;
}
