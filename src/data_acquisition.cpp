#include "dtn_edge/data_acquisition.hpp"
#include "dtn_edge/log.hpp"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <utility>
#include <vector>

#ifndef EPOLLRDHUP
#define EPOLLRDHUP 0
#endif

namespace {

constexpr int kPollIntervalMs = 200;
constexpr std::size_t kReadBudgetPerEvent = 256 * 1024;
constexpr std::size_t kWriteBudgetPerEvent = 256 * 1024;

bool send_best_effort(int fd, const char* data, std::size_t length) {
    std::size_t sent = 0;
    while (sent < length) {
        const ssize_t n = ::send(fd, data + sent, length - sent, MSG_NOSIGNAL);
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

} // namespace

DataAcquisition::DataAcquisition(
    std::string socket_path,
    std::function<bool(const std::string&)> callback,
    CommandHandler command_handler,
    AcquisitionOptions options
)
    : socket_path_(std::move(socket_path)),
      callback_(std::move(callback)),
      command_handler_(std::move(command_handler)),
      options_(std::move(options))
{
    if (!callback_) {
        throw std::invalid_argument("Callback invalide");
    }
    if (options_.max_clients < 1) {
        options_.max_clients = 1;
    }
    if (options_.idle_timeout_ms < 1) {
        options_.idle_timeout_ms = 1;
    }
    if (options_.max_line_bytes < 1024) {
        options_.max_line_bytes = 1024;
    }
    if (options_.max_output_bytes < 1024) {
        options_.max_output_bytes = 1024;
    }
}

bool DataAcquisition::set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return false;
    }
    const int fd_flags = ::fcntl(fd, F_GETFD, 0);
    if (fd_flags >= 0) {
        ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
    }
    return true;
}

void DataAcquisition::stop() {
    if (stop_.exchange(true)) {
        return;
    }

    // eventfd wakes epoll_wait immediately instead of waiting for the 200 ms
    // poll timeout.
    const int wake = wake_fd_.load();
    if (wake >= 0) {
        const std::uint64_t one = 1;
        const ssize_t ignored = ::write(wake, &one, sizeof(one));
        (void)ignored;
    }

    // Fallback if stop() races with startup: unblock accept().
    const int listener = listen_fd_.load();
    if (listener >= 0) {
        ::shutdown(listener, SHUT_RDWR);
    }
}

bool DataAcquisition::peer_allowed(const Client& client) const {
    if (options_.allowed_uids.empty()) {
        return true;
    }
    for (uid_t uid : options_.allowed_uids) {
        if (uid == client.uid) {
            return true;
        }
    }
    return false;
}

void DataAcquisition::update_events(int fd, const Client& client) {
    epoll_event event{};
    // Once the peer has half-closed, watching EPOLLIN/EPOLLRDHUP would spin on
    // level-triggered EOF. Only watch EPOLLOUT until the reply is flushed.
    if (!client.peer_closed) {
        event.events |= EPOLLIN;
    }
    if (client.output_offset < client.output.size()) {
        event.events |= EPOLLOUT;
    }
    event.data.fd = fd;
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &event);
}

void DataAcquisition::close_client(int fd) {
    const auto it = clients_.find(fd);
    if (it == clients_.end()) {
        return;
    }
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
    ::close(fd);
    clients_.erase(it);
}

void DataAcquisition::queue_reply(Client& client, std::string reply) {
    if (reply.empty()) {
        reply = "ERROR";
    }
    if (reply.back() != '\n') {
        reply.push_back('\n');
    }

    const std::size_t pending = client.output.size() - client.output_offset;
    if (pending + reply.size() > options_.max_output_bytes) {
        dtn::Logger::warn(
            "acquisition",
            "client output limit exceeded; closing connection"
        );
        client.close_after_write = true;
        return;
    }

    client.output += reply;
    update_events(client.fd, client);
}

void DataAcquisition::process_input(Client& client) {
    // Drain every complete line currently buffered. The read budget bounds the
    // work per event, and client.input is bounded by max_line_bytes, so a
    // client cannot force unbounded CPU or memory here. Leaving complete
    // lines in the user-space buffer would stall them: epoll is level
    // triggered on the kernel socket, not on our std::string.
    while (true) {
        const std::size_t newline = client.input.find('\n');
        if (newline == std::string::npos) {
            if (client.input.size() > options_.max_line_bytes) {
                dtn::Logger::warn(
                    "acquisition",
                    "client line exceeds the configured limit; closing connection"
                );
                client.input.clear();
                queue_reply(client, "ERROR line too long");
                client.close_after_write = true;
            }
            return;
        }

        if (newline > options_.max_line_bytes) {
            dtn::Logger::warn(
                "acquisition",
                "client line exceeds the configured limit; closing connection"
            );
            client.input.clear();
            queue_reply(client, "ERROR line too long");
            client.close_after_write = true;
            return;
        }

        std::string line = client.input.substr(0, newline);
        client.input.erase(0, newline + 1);

        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        queue_reply(client, handle_line(line));

        if (client.close_after_write) {
            return;
        }
    }
}

std::string DataAcquisition::handle_line(const std::string& line) {
    // Protocol v2: the full line is dispatched to the daemon command handler.
    if (command_handler_ && line.rfind("DTN/2 ", 0) == 0) {
        std::string reply;
        try {
            reply = command_handler_(line);
        }
        catch (const std::exception& e) {
            dtn::Logger::error(
                "acquisition",
                std::string("v2 command failed: ") + e.what()
            );
            reply = "DTN/2 {\"ok\":false,\"error\":\"internal\"}";
        }
        catch (...) {
            dtn::Logger::error("acquisition", "v2 command failed: unknown error");
            reply = "DTN/2 {\"ok\":false,\"error\":\"internal\"}";
        }

        while (!reply.empty() &&
               (reply.back() == '\n' || reply.back() == '\r')) {
            reply.pop_back();
        }
        if (reply.empty()) {
            reply = "DTN/2 {\"ok\":false,\"error\":\"internal\"}";
        }
        return reply;
    }

    // Legacy v1: one raw payload line per connection interaction.
    if (!line.empty()) {
        dtn::Logger::debug(
            "acquisition",
            "legacy message received (" + std::to_string(line.size()) + " bytes)"
        );

        bool saved = false;
        try {
            saved = callback_(line);
        }
        catch (const std::exception& e) {
            dtn::Logger::error(
                "acquisition",
                std::string("v1 handler failed: ") + e.what()
            );
            saved = false;
        }
        catch (...) {
            dtn::Logger::error("acquisition", "v1 handler failed: unknown error");
            saved = false;
        }

        return saved ? "OK" : "ERROR";
    }

    return "ERROR";
}

void DataAcquisition::accept_clients() {
    while (!stop_.load()) {
        const int fd = ::accept(listen_fd_.load(), nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            dtn::Logger::warn(
                "acquisition",
                std::string("accept() failed: ") + std::strerror(errno)
            );
            return;
        }

        if (!set_nonblocking(fd)) {
            ::close(fd);
            continue;
        }

        if (static_cast<int>(clients_.size()) >= options_.max_clients) {
            static const char kBusy[] = "ERROR server_busy\n";
            send_best_effort(fd, kBusy, sizeof(kBusy) - 1);
            ::close(fd);
            dtn::Logger::warn(
                "acquisition",
                "connection rejected: max_clients reached"
            );
            continue;
        }

        Client client;
        client.fd = fd;
        client.last_activity = std::chrono::steady_clock::now();

        struct ucred credentials {};
        socklen_t length = sizeof(credentials);
        if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length) == 0) {
            client.uid = credentials.uid;
            client.gid = credentials.gid;
            client.pid = credentials.pid;
        }

        if (!peer_allowed(client)) {
            static const char kDenied[] = "ERROR permission_denied\n";
            send_best_effort(fd, kDenied, sizeof(kDenied) - 1);
            ::close(fd);
            dtn::Logger::warn(
                "acquisition",
                "connection rejected by socket.allowed_uids (uid=" +
                std::to_string(client.uid) + ")"
            );
            continue;
        }

        epoll_event event{};
        event.events = EPOLLIN;
        event.data.fd = fd;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) < 0) {
            ::close(fd);
            continue;
        }

        clients_.emplace(fd, std::move(client));
        dtn::Logger::debug(
            "acquisition",
            "client connected fd=" + std::to_string(fd) +
            " uid=" + std::to_string(credentials.uid)
        );
    }
}

void DataAcquisition::handle_readable(int fd) {
    auto it = clients_.find(fd);
    if (it == clients_.end()) {
        return;
    }

    Client& client = it->second;
    char buffer[8192];
    std::size_t budget = kReadBudgetPerEvent;

    while (budget > 0 && !stop_.load()) {
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);

        if (n > 0) {
            const std::size_t received = static_cast<std::size_t>(n);
            client.input.append(buffer, received);
            client.last_activity = std::chrono::steady_clock::now();
            budget = (received >= budget) ? 0 : budget - received;

            process_input(client);

            if (client.close_after_write) {
                break;
            }
            continue;
        }

        if (n == 0) {
            // Peer half-closed (or fully closed) its write side. Keep any
            // queued reply and flush it before closing.
            client.peer_closed = true;
            break;
        }

        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }

        close_client(fd);
        return;
    }

    // close_client() may have been called from process_input via a future
    // extension; re-check before touching the reference.
    it = clients_.find(fd);
    if (it == clients_.end()) {
        return;
    }

    if (it->second.output_offset >= it->second.output.size() &&
        (it->second.close_after_write || it->second.peer_closed)) {
        close_client(fd);
        return;
    }

    update_events(fd, it->second);
}

void DataAcquisition::handle_writable(int fd) {
    auto it = clients_.find(fd);
    if (it == clients_.end()) {
        return;
    }

    Client& client = it->second;
    std::size_t budget = kWriteBudgetPerEvent;

    while (client.output_offset < client.output.size() && budget > 0) {
        const char* data = client.output.data() + client.output_offset;
        const std::size_t remaining = client.output.size() - client.output_offset;
        const ssize_t n = ::send(fd, data, remaining, MSG_NOSIGNAL);

        if (n > 0) {
            client.output_offset += static_cast<std::size_t>(n);
            client.last_activity = std::chrono::steady_clock::now();
            const std::size_t sent = static_cast<std::size_t>(n);
            budget = (sent >= budget) ? 0 : budget - sent;
            continue;
        }

        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            update_events(fd, client);
            return;
        }

        close_client(fd);
        return;
    }

    if (client.output_offset >= client.output.size()) {
        client.output.clear();
        client.output_offset = 0;

        if (client.close_after_write || client.peer_closed) {
            close_client(fd);
            return;
        }
    }
    else if (client.output_offset > 64 * 1024) {
        // Bound memory for a client that is slowly draining a large reply.
        client.output.erase(0, client.output_offset);
        client.output_offset = 0;
    }

    update_events(fd, client);
}

void DataAcquisition::check_timeouts() {
    const auto now = std::chrono::steady_clock::now();
    std::vector<int> expired;

    for (const auto& entry : clients_) {
        const auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - entry.second.last_activity
        ).count();
        if (idle >= options_.idle_timeout_ms) {
            expired.push_back(entry.first);
        }
    }

    for (int fd : expired) {
        dtn::Logger::debug(
            "acquisition",
            "client idle timeout fd=" + std::to_string(fd)
        );
        close_client(fd);
    }
}

void DataAcquisition::run() {
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
        throw std::runtime_error(
            std::string("epoll_create1 failed: ") + std::strerror(errno)
        );
    }

    const int wake = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake < 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
        throw std::runtime_error(
            std::string("eventfd failed: ") + std::strerror(errno)
        );
    }
    wake_fd_.store(wake);

    epoll_event wake_event{};
    wake_event.events = EPOLLIN;
    wake_event.data.fd = wake;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake, &wake_event) < 0) {
        ::close(wake);
        ::close(epoll_fd_);
        wake_fd_.store(-1);
        epoll_fd_ = -1;
        throw std::runtime_error("epoll_ctl(eventfd) failed");
    }

    const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) {
        ::close(wake);
        ::close(epoll_fd_);
        wake_fd_.store(-1);
        epoll_fd_ = -1;
        throw std::runtime_error("Erreur creation socket");
    }

    if (!set_nonblocking(listener)) {
        ::close(listener);
        ::close(wake);
        ::close(epoll_fd_);
        wake_fd_.store(-1);
        epoll_fd_ = -1;
        throw std::runtime_error("cannot set listening socket non-blocking");
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;

    if (socket_path_.size() >= sizeof(addr.sun_path)) {
        ::close(listener);
        ::close(wake);
        ::close(epoll_fd_);
        wake_fd_.store(-1);
        epoll_fd_ = -1;
        throw std::runtime_error("Chemin socket trop long");
    }

    std::strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);

    // Create the runtime directory (for example /run/dtn-edge) when the
    // service manager has not done so already. The daemon must not fail late
    // with an opaque bind() error on a fresh boot.
    {
        std::error_code ec;
        const std::filesystem::path parent =
            std::filesystem::path(socket_path_).parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                ::close(listener);
                ::close(wake);
                ::close(epoll_fd_);
                wake_fd_.store(-1);
                epoll_fd_ = -1;
                throw std::runtime_error(
                    "cannot create socket directory " + parent.string() +
                    ": " + ec.message()
                );
            }
        }
    }

    unlink(socket_path_.c_str());

    // A fresh AF_UNIX socket is created with the process umask applied. Set a
    // restrictive umask for the bind so the socket is never world-accessible,
    // even for the short interval before chmod() below.
    const mode_t previous_umask = ::umask(0077);
    const int bind_result =
        ::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    ::umask(previous_umask);

    if (bind_result == -1) {
        const std::string detail = std::strerror(errno);
        ::close(listener);
        ::close(wake);
        ::close(epoll_fd_);
        wake_fd_.store(-1);
        epoll_fd_ = -1;
        throw std::runtime_error("Erreur bind(): " + detail);
    }

    if (::listen(listener, options_.backlog) == -1) {
        const std::string detail = std::strerror(errno);
        ::close(listener);
        unlink(socket_path_.c_str());
        ::close(wake);
        ::close(epoll_fd_);
        wake_fd_.store(-1);
        epoll_fd_ = -1;
        throw std::runtime_error("Erreur listen(): " + detail);
    }

    if (::chmod(socket_path_.c_str(),
                static_cast<mode_t>(options_.socket_mode & 0777)) != 0) {
        dtn::Logger::warn(
            "acquisition",
            "cannot set socket mode on " + socket_path_ + ": " +
            std::strerror(errno)
        );
    }

    listen_fd_.store(listener);

    epoll_event listen_event{};
    listen_event.events = EPOLLIN;
    listen_event.data.fd = listener;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listener, &listen_event) < 0) {
        ::close(listener);
        listen_fd_.store(-1);
        ::close(wake);
        ::close(epoll_fd_);
        wake_fd_.store(-1);
        epoll_fd_ = -1;
        unlink(socket_path_.c_str());
        throw std::runtime_error("epoll_ctl(listener) failed");
    }

    dtn::Logger::info(
        "acquisition",
        "listening on " + socket_path_ +
        " max_clients=" + std::to_string(options_.max_clients)
    );

    epoll_event events[64];

    while (!stop_.load()) {
        const int count = ::epoll_wait(epoll_fd_, events, 64, kPollIntervalMs);

        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            dtn::Logger::error(
                "acquisition",
                std::string("epoll_wait failed: ") + std::strerror(errno)
            );
            break;
        }

        for (int i = 0; i < count; ++i) {
            const int fd = events[i].data.fd;

            if (fd == wake_fd_.load()) {
                std::uint64_t drained = 0;
                const ssize_t ignored = ::read(fd, &drained, sizeof(drained));
                (void)ignored;
                continue;
            }

            if (fd == listen_fd_.load()) {
                accept_clients();
                continue;
            }

            auto it = clients_.find(fd);
            if (it == clients_.end()) {
                continue;
            }

            if (events[i].events & EPOLLIN) {
                handle_readable(fd);
            }

            it = clients_.find(fd);
            if (it == clients_.end()) {
                continue;
            }

            if (events[i].events & EPOLLOUT) {
                handle_writable(fd);
            }

            it = clients_.find(fd);
            if (it == clients_.end()) {
                continue;
            }

            if (events[i].events & (EPOLLERR | EPOLLHUP)) {
                // Abnormal hangup/error: the peer is gone, so a queued reply
                // cannot be trusted to arrive. Close immediately.
                close_client(fd);
            }
        }

        check_timeouts();
    }

    // Close all clients first so their descriptors are not leaked.
    std::vector<int> remaining;
    remaining.reserve(clients_.size());
    for (const auto& entry : clients_) {
        remaining.push_back(entry.first);
    }
    for (int fd : remaining) {
        close_client(fd);
    }

    const int listener_fd = listen_fd_.exchange(-1);
    if (listener_fd >= 0) {
        ::close(listener_fd);
    }

    const int wake_fd = wake_fd_.exchange(-1);
    if (wake_fd >= 0) {
        ::close(wake_fd);
    }

    if (epoll_fd_ >= 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
    }

    unlink(socket_path_.c_str());
    dtn::Logger::info("acquisition", "stopped");
}
