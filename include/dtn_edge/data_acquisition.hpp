#pragma once

#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

// Bounded resources for the local acquisition server. Everything is
// configurable through the daemon configuration (socket.*).
struct AcquisitionOptions {
    int max_clients{64};
    int idle_timeout_ms{5000};
    std::size_t max_line_bytes{2 * 1024 * 1024};
    std::size_t max_output_bytes{1024 * 1024};
    int backlog{64};
    mode_t socket_mode{0660};
    // Empty = accept any local uid. Otherwise SO_PEERCRED must match.
    std::vector<uid_t> allowed_uids;
};

class DataAcquisition {
public:
    // Handler for a protocol v2 command line (starting with "DTN/2 ").
    // It receives the whole line and returns the whole response line.
    using CommandHandler = std::function<std::string(const std::string&)>;

    // callback: protocol v1 payload handler (raw line, replies OK/ERROR).
    // command_handler: optional protocol v2 dispatcher (submit/status/health/...).
    DataAcquisition(
        std::string socket_path,
        std::function<bool(const std::string&)> callback,
        CommandHandler command_handler = {},
        AcquisitionOptions options = {}
    );

    // Runs the non-blocking epoll server until stop()/SIGTERM. Single-threaded
    // event loop: connected clients never block each other and all protocol
    // handlers run serially, which keeps message intake race-free.
    void run();

    // Requests shutdown and wakes epoll immediately.
    void stop();

private:
    struct Client {
        int fd{-1};
        std::string input;
        std::string output;
        std::size_t output_offset{0};
        std::chrono::steady_clock::time_point last_activity;
        uid_t uid{0};
        gid_t gid{0};
        pid_t pid{0};
        bool close_after_write{false};
        // The peer half-closed its write side. Any queued reply must still be
        // flushed before the connection is closed.
        bool peer_closed{false};
    };

    bool set_nonblocking(int fd);
    void accept_clients();
    void handle_readable(int fd);
    void handle_writable(int fd);
    void process_input(Client& client);
    void queue_reply(Client& client, std::string reply);
    std::string handle_line(const std::string& line);
    void update_events(int fd, const Client& client);
    void close_client(int fd);
    void check_timeouts();
    bool peer_allowed(const Client& client) const;

    std::string socket_path_;
    std::function<bool(const std::string&)> callback_;
    CommandHandler command_handler_;
    AcquisitionOptions options_;

    std::atomic<bool> stop_{false};
    std::atomic<int> listen_fd_{-1};
    std::atomic<int> wake_fd_{-1};
    int epoll_fd_{-1};

    std::unordered_map<int, Client> clients_;
};
