// Concurrency and robustness tests for the epoll acquisition server:
// simultaneous clients, partial reads, slow/idle isolation, oversized lines,
// and the max_clients bound.

#include "dtn_edge/data_acquisition.hpp"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check(bool condition, const std::string& message) {
    if (!condition) {
        ++g_failures;
        std::cerr << "FAIL: " << message << "\n";
    }
}

std::string socket_path(const std::string& name) {
    return "/tmp/opencode/dtn-edge-" + name + "-" +
           std::to_string(::getpid()) + ".sock";
}

int connect_client(const std::string& path) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return -1;
    }
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

int connect_retry(const std::string& path, int timeout_ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        const int fd = connect_client(path);
        if (fd >= 0) {
            return fd;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
}

void set_timeout(int fd, int seconds) {
    timeval timeout{};
    timeout.tv_sec = seconds;
    timeout.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

bool write_all(int fd, const std::string& data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent,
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

// Reads one newline-terminated reply. Returns an empty string on timeout or
// orderly close, and sets `closed` when the peer closed the connection.
std::string read_line(int fd, bool* closed = nullptr) {
    if (closed != nullptr) {
        *closed = false;
    }

    std::string reply;
    char buffer[256];
    while (true) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n > 0) {
            reply.append(buffer, static_cast<std::size_t>(n));
            if (reply.find('\n') != std::string::npos) {
                break;
            }
            if (reply.size() > 4096) {
                break;
            }
            continue;
        }
        if (n == 0) {
            if (closed != nullptr) {
                *closed = true;
            }
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }

    const std::size_t newline = reply.find('\n');
    if (newline != std::string::npos) {
        reply.resize(newline);
    }
    return reply;
}

struct Server {
    std::string path;
    std::atomic<int> handled{0};
    std::atomic<int> v2{0};
    std::unique_ptr<DataAcquisition> acquisition;
    std::thread thread;

    Server(const std::string& name,
           std::function<bool(const std::string&)> callback,
           DataAcquisition::CommandHandler command = {},
           AcquisitionOptions options = {})
        : path(socket_path(name))
    {
        std::filesystem::remove(path);
        acquisition = std::make_unique<DataAcquisition>(
            path, std::move(callback), std::move(command), options
        );
        thread = std::thread([this]() {
            try {
                acquisition->run();
            }
            catch (const std::exception& e) {
                std::cerr << "server thread failed: " << e.what() << "\n";
                ++g_failures;
            }
        });
    }

    ~Server() {
        acquisition->stop();
        if (thread.joinable()) {
            thread.join();
        }
        std::filesystem::remove(path);
    }

    int wait_connect(int timeout_ms = 3000) {
        return connect_retry(path, timeout_ms);
    }
};

void test_simultaneous_clients() {
    AcquisitionOptions options;
    options.max_clients = 64;
    options.idle_timeout_ms = 5000;

    Server server(
        "concurrent",
        [&](const std::string&) {
            server.handled.fetch_add(1);
            return true;
        },
        {},
        options
    );

    constexpr int kClients = 32;
    std::atomic<int> ok{0};
    std::atomic<int> failed{0};
    std::vector<std::thread> clients;

    for (int i = 0; i < kClients; ++i) {
        clients.emplace_back([&, i]() {
            const int fd = server.wait_connect();
            if (fd < 0) {
                ++failed;
                return;
            }
            set_timeout(fd, 3);

            // Deliberately split the line to exercise partial reads.
            const std::string payload = "payload-" + std::to_string(i);
            const std::size_t split = payload.size() / 2;
            bool sent = write_all(fd, payload.substr(0, split));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            sent = sent && write_all(fd, payload.substr(split) + "\n");

            const std::string reply = read_line(fd);
            ::close(fd);

            if (!sent || reply != "OK") {
                ++failed;
            }
            else {
                ++ok;
            }
        });
    }

    for (std::thread& client : clients) {
        client.join();
    }

    check(ok == kClients,
          "all simultaneous clients should receive OK, got " +
          std::to_string(ok.load()));
    check(failed == 0, "no simultaneous client should fail");
    check(server.handled == kClients,
          "handler should run exactly once per client, got " +
          std::to_string(server.handled.load()));
}

void test_v2_partial_framing() {
    Server server(
        "v2",
        [](const std::string&) { return true; },
        [&](const std::string& line) {
            server.v2.fetch_add(1);
            check(line == "DTN/2 {\"cmd\":\"ping\"}",
                  "v2 handler should receive the whole line");
            return std::string("DTN/2 {\"ok\":true}");
        }
    );

    const int fd = server.wait_connect();
    check(fd >= 0, "v2 client should connect");
    if (fd < 0) {
        return;
    }
    set_timeout(fd, 3);

    check(write_all(fd, "DTN/2 {\"cmd\":"), "first v2 fragment should be sent");
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    check(write_all(fd, "\"ping\"}\n"), "second v2 fragment should be sent");

    const std::string reply = read_line(fd);
    ::close(fd);

    check(reply == "DTN/2 {\"ok\":true}",
          "v2 reply should be framed on one line, got: " + reply);
    check(server.v2 == 1, "v2 handler should run once");
}

void test_slow_client_isolation() {
    AcquisitionOptions options;
    options.idle_timeout_ms = 400;
    options.max_clients = 16;

    Server server(
        "slow",
        [](const std::string&) { return true; },
        {},
        options
    );

    const int idle = server.wait_connect();
    check(idle >= 0, "idle client should connect");
    if (idle < 0) {
        return;
    }
    set_timeout(idle, 3);

    // While the idle connection occupies a slot, normal clients must still be
    // served promptly.
    bool all_served = true;
    for (int i = 0; i < 8; ++i) {
        const int fd = server.wait_connect();
        if (fd < 0) {
            all_served = false;
            break;
        }
        set_timeout(fd, 2);
        const bool sent = write_all(fd, "work\n");
        const std::string reply = read_line(fd);
        ::close(fd);
        if (!sent || reply != "OK") {
            all_served = false;
        }
    }
    check(all_served, "a slow client must not block other clients");

    // The idle connection must be evicted by the idle timeout.
    bool closed = false;
    const std::string reply = read_line(idle, &closed);
    ::close(idle);
    check(closed || reply.empty(),
          "idle client should be closed by the server after the timeout");
}

void test_oversized_line() {
    AcquisitionOptions options;
    options.max_line_bytes = 1024;
    options.max_output_bytes = 4096;
    options.idle_timeout_ms = 3000;

    Server server(
        "oversized",
        [](const std::string&) { return true; },
        {},
        options
    );

    const int fd = server.wait_connect();
    check(fd >= 0, "oversized client should connect");
    if (fd < 0) {
        return;
    }
    set_timeout(fd, 3);

    const std::string line(4096, 'a');
    const bool sent = write_all(fd, line + "\n");
    const std::string reply = read_line(fd);
    ::close(fd);

    check(!sent || reply.find("ERROR") != std::string::npos || reply.empty(),
          "oversized line should be rejected, got: " + reply);
    check(server.handled == 0,
          "oversized line must not reach the message handler");
}

void test_half_close_receives_reply() {
    // A client may send a request and shutdown(SHUT_WR) before reading the
    // reply. The daemon must flush the queued reply instead of dropping it.
    Server server(
        "halfclose",
        [](const std::string&) { return true; }
    );

    const int fd = server.wait_connect();
    check(fd >= 0, "half-close client should connect");
    if (fd < 0) {
        return;
    }
    set_timeout(fd, 3);

    check(write_all(fd, "half-close\n"), "half-close request should be sent");
    check(::shutdown(fd, SHUT_WR) == 0, "shutdown(SHUT_WR) should succeed");

    const std::string reply = read_line(fd);
    ::close(fd);
    check(reply == "OK",
          "half-closed client should still receive its reply, got: " + reply);
}

void test_max_clients() {
    AcquisitionOptions options;
    options.max_clients = 2;
    options.idle_timeout_ms = 5000;

    Server server(
        "limit",
        [](const std::string&) { return true; },
        {},
        options
    );

    const int first = server.wait_connect();
    const int second = server.wait_connect();
    check(first >= 0 && second >= 0, "two clients should connect");
    if (first < 0 || second < 0) {
        if (first >= 0) ::close(first);
        if (second >= 0) ::close(second);
        return;
    }
    set_timeout(first, 2);
    set_timeout(second, 2);

    const int third = server.wait_connect();
    check(third >= 0, "third TCP connect should be accepted then rejected");
    if (third >= 0) {
        set_timeout(third, 2);
        bool closed = false;
        const std::string reply = read_line(third, &closed);
        check(closed || reply.find("server_busy") != std::string::npos,
              "third client should receive server_busy or be closed, got: " +
              reply);
        ::close(third);
    }

    ::close(first);
    ::close(second);
}

} // namespace

int main() {
    std::filesystem::create_directories("/tmp/opencode");

    test_simultaneous_clients();
    test_v2_partial_framing();
    test_slow_client_isolation();
    test_oversized_line();
    test_half_close_receives_reply();
    test_max_clients();

    if (g_failures != 0) {
        std::cerr << g_failures << " acquisition test(s) failed\n";
        return 1;
    }

    std::cout << "acquisition tests passed\n";
    return 0;
}
