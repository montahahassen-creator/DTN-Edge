#include "dtn/client.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dtn {
namespace {

using Clock = std::chrono::steady_clock;

// A v2 reply is a small JSON object (health/stats included).
constexpr std::size_t kMaxReplyLength = 64 * 1024;

constexpr const char* kProtocolPrefix = "DTN/2 ";

enum class IoStatus {
    Ok,
    Timeout,
    Error,
};

struct Fd {
    int value{-1};

    ~Fd() {
        if (value >= 0) {
            ::close(value);
        }
    }

    Fd() = default;
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

std::string env_value(const char* name) {
    const char* value = std::getenv(name);
    return value == nullptr ? std::string{} : std::string{value};
}

// Converts an absolute deadline into the millisecond value poll() expects.
int poll_timeout(Clock::time_point deadline, bool& expired) {
    const auto now = Clock::now();
    if (now >= deadline) {
        expired = true;
        return 0;
    }

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - now
    ).count();

    expired = false;
    return static_cast<int>(std::min<std::int64_t>(ms, INT_MAX));
}

IoStatus connect_unix(const std::string& path,
                      Clock::time_point deadline,
                      Fd& fd_out,
                      std::string& error) {
    sockaddr_un addr{};
    if (path.empty() || path.size() >= sizeof(addr.sun_path)) {
        error = "invalid Unix socket path";
        return IoStatus::Error;
    }

    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        error = std::string("socket() failed: ") + std::strerror(errno);
        return IoStatus::Error;
    }
    fd_out.value = fd;

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        if (errno != EINPROGRESS && errno != EALREADY) {
            error = std::string("connect(") + path + ") failed: "
                  + std::strerror(errno);
            return IoStatus::Error;
        }

        bool expired = false;
        pollfd pfd{fd, POLLOUT, 0};
        int rc = 0;
        while ((rc = ::poll(&pfd, 1, poll_timeout(deadline, expired))) < 0
               && errno == EINTR) {
        }

        if (expired || rc == 0) {
            error = "connect(" + path + ") timed out";
            return IoStatus::Timeout;
        }
        if (rc < 0) {
            error = std::string("poll() failed: ") + std::strerror(errno);
            return IoStatus::Error;
        }

        int socket_error = 0;
        socklen_t length = sizeof(socket_error);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &length) < 0
            || socket_error != 0) {
            error = std::string("connect(") + path + ") failed: "
                  + std::strerror(socket_error == 0 ? errno : socket_error);
            return IoStatus::Error;
        }
    }

    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
        error = std::string("fcntl() failed: ") + std::strerror(errno);
        return IoStatus::Error;
    }

    bool expired = false;
    const int timeout_ms = poll_timeout(deadline, expired);
    if (expired) {
        error = "connect(" + path + ") timed out";
        return IoStatus::Timeout;
    }

    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    return IoStatus::Ok;
}

IoStatus send_all(int fd,
                  const char* data,
                  std::size_t length,
                  Clock::time_point deadline,
                  std::string& error) {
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
        if (n == 0) {
            error = "connection closed while sending";
            return IoStatus::Error;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            error = std::string("send() failed: ") + std::strerror(errno);
            return IoStatus::Error;
        }

        bool expired = false;
        pollfd pfd{fd, POLLOUT, 0};
        const int rc = ::poll(&pfd, 1, poll_timeout(deadline, expired));
        if (expired || rc == 0) {
            error = "send() timed out";
            return IoStatus::Timeout;
        }
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        if (rc < 0) {
            error = std::string("poll() failed: ") + std::strerror(errno);
            return IoStatus::Error;
        }
    }

    return IoStatus::Ok;
}

// Reads one reply line: "OK"/"ERROR" (v1) or "DTN/2 {...}" (v2).
IoStatus read_reply(int fd,
                    Clock::time_point deadline,
                    std::string& reply,
                    std::string& error) {
    reply.clear();

    while (true) {
        char c = 0;
        const ssize_t n = ::recv(fd, &c, 1, 0);

        if (n == 1) {
            if (c == '\n') {
                if (!reply.empty() && reply.back() == '\r') {
                    reply.pop_back();
                }
                return IoStatus::Ok;
            }
            if (reply.size() >= kMaxReplyLength) {
                error = "daemon reply is too long";
                return IoStatus::Error;
            }
            reply.push_back(c);
            continue;
        }
        if (n == 0) {
            error = "daemon closed the connection without a reply";
            return IoStatus::Error;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            error = std::string("recv() failed: ") + std::strerror(errno);
            return IoStatus::Error;
        }

        bool expired = false;
        pollfd pfd{fd, POLLIN, 0};
        const int rc = ::poll(&pfd, 1, poll_timeout(deadline, expired));
        if (expired || rc == 0) {
            error = "timed out waiting for daemon reply";
            return IoStatus::Timeout;
        }
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        if (rc < 0) {
            error = std::string("poll() failed: ") + std::strerror(errno);
            return IoStatus::Error;
        }
    }
}

ErrorCode io_error(IoStatus status, const std::string& detail) {
    if (status == IoStatus::Timeout) {
        return ErrorCode::Timeout;
    }
    (void)detail;
    return ErrorCode::Transport;
}

std::chrono::milliseconds effective_timeout(std::chrono::milliseconds requested,
                                            std::chrono::milliseconds fallback) {
    return requested.count() > 0 ? requested : fallback;
}

// ---------------------------------------------------------------------------
// Minimal JSON helpers for protocol v2 (no external dependency).
// ---------------------------------------------------------------------------

std::string json_escape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);

    for (unsigned char c : value) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    static const char hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out += hex[(c >> 4) & 0x0F];
                    out += hex[c & 0x0F];
                }
                else {
                    out += static_cast<char>(c);
                }
        }
    }

    return out;
}

bool parse_json_string(const std::string& text, std::size_t& pos, std::string& out) {
    if (pos >= text.size() || text[pos] != '"') {
        return false;
    }
    ++pos;
    out.clear();

    while (pos < text.size()) {
        const unsigned char c = static_cast<unsigned char>(text[pos++]);

        if (c == '"') {
            return true;
        }

        if (c != '\\') {
            out.push_back(static_cast<char>(c));
            continue;
        }

        if (pos >= text.size()) {
            return false;
        }

        const char escape = text[pos++];
        switch (escape) {
            case '"':  out.push_back('"');  break;
            case '\\': out.push_back('\\'); break;
            case '/':  out.push_back('/');  break;
            case 'b':  out.push_back('\b'); break;
            case 'f':  out.push_back('\f'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case 'u': {
                if (pos + 4 > text.size()) {
                    return false;
                }
                unsigned int code = 0;
                for (int i = 0; i < 4; ++i) {
                    const char h = text[pos++];
                    code <<= 4;
                    if (h >= '0' && h <= '9') {
                        code |= static_cast<unsigned int>(h - '0');
                    }
                    else if (h >= 'a' && h <= 'f') {
                        code |= static_cast<unsigned int>(h - 'a' + 10);
                    }
                    else if (h >= 'A' && h <= 'F') {
                        code |= static_cast<unsigned int>(h - 'A' + 10);
                    }
                    else {
                        return false;
                    }
                }

                if (code <= 0x7F) {
                    out.push_back(static_cast<char>(code));
                }
                else if (code <= 0x7FF) {
                    out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                }
                else {
                    out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                }
                break;
            }
            default:
                return false;
        }
    }

    return false;
}

bool json_value_position(const std::string& json,
                         const std::string& key,
                         std::size_t& pos) {
    const std::string needle = "\"" + key + "\"";
    const std::size_t key_pos = json.find(needle);

    if (key_pos == std::string::npos) {
        return false;
    }

    const std::size_t colon = json.find(':', key_pos + needle.size());
    if (colon == std::string::npos) {
        return false;
    }

    pos = colon + 1;
    while (pos < json.size() &&
           std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }

    return pos < json.size();
}

bool json_get_string(const std::string& json,
                     const std::string& key,
                     std::string& out) {
    std::size_t pos = 0;
    return json_value_position(json, key, pos)
        && parse_json_string(json, pos, out);
}

bool json_get_int64(const std::string& json,
                    const std::string& key,
                    long long& out) {
    std::size_t pos = 0;
    if (!json_value_position(json, key, pos)) {
        return false;
    }

    bool negative = false;
    if (json[pos] == '-') {
        negative = true;
        ++pos;
    }

    if (pos >= json.size() ||
        !std::isdigit(static_cast<unsigned char>(json[pos]))) {
        return false;
    }

    // Reject oversized numeric fields instead of overflowing a signed
    // accumulator (undefined behaviour) when a daemon replies with junk.
    const unsigned long long limit = negative
        ? static_cast<unsigned long long>(LLONG_MAX) + 1ULL
        : static_cast<unsigned long long>(LLONG_MAX);

    unsigned long long value = 0;
    while (pos < json.size() &&
           std::isdigit(static_cast<unsigned char>(json[pos]))) {
        const unsigned int digit =
            static_cast<unsigned int>(json[pos] - '0');
        if (value > (limit - digit) / 10ULL) {
            return false;
        }
        value = value * 10ULL + digit;
        ++pos;
    }

    if (negative) {
        out = (value == static_cast<unsigned long long>(LLONG_MAX) + 1ULL)
            ? LLONG_MIN
            : -static_cast<long long>(value);
    }
    else {
        out = static_cast<long long>(value);
    }
    return true;
}

bool json_get_int(const std::string& json,
                  const std::string& key,
                  int& out) {
    long long value = 0;
    if (!json_get_int64(json, key, value)) {
        return false;
    }
    out = static_cast<int>(value);
    return true;
}

bool json_get_bool(const std::string& json,
                   const std::string& key,
                   bool& out) {
    std::size_t pos = 0;
    if (!json_value_position(json, key, pos)) {
        return false;
    }

    if (json.compare(pos, 4, "true") == 0) {
        out = true;
        return true;
    }
    if (json.compare(pos, 5, "false") == 0) {
        out = false;
        return true;
    }

    return false;
}

bool valid_message_id(const std::string& id) {
    if (id.empty() || id.size() > 256) {
        return false;
    }
    for (char c : id) {
        if (c == '\n' || c == '\r' || c == '\0') {
            return false;
        }
    }
    return true;
}

ErrorCode map_daemon_error(const std::string& code) {
    if (code == "invalid_argument") {
        return ErrorCode::InvalidArgument;
    }
    if (code == "storage") {
        return ErrorCode::Storage;
    }
    if (code == "not_found") {
        return ErrorCode::NotFound;
    }
    if (code == "unknown_command") {
        return ErrorCode::Protocol;
    }
    return ErrorCode::Rejected;
}

// Sends one request line and reads one reply line.
ErrorCode perform_request(const std::string& socket_path,
                          const std::string& request,
                          Clock::time_point deadline,
                          std::string& reply,
                          std::string& detail) {
    Fd fd;
    const IoStatus connected = connect_unix(
        socket_path, deadline, fd, detail
    );
    if (connected != IoStatus::Ok) {
        return io_error(connected, detail);
    }

    const std::string wire = request + "\n";
    const IoStatus sent = send_all(
        fd.value, wire.data(), wire.size(), deadline, detail
    );
    if (sent != IoStatus::Ok) {
        return io_error(sent, detail);
    }

    const IoStatus received = read_reply(fd.value, deadline, reply, detail);
    if (received != IoStatus::Ok) {
        return io_error(received, detail);
    }

    return ErrorCode::Ok;
}

MessageState parse_state(const std::string& value) {
    if (value == "PENDING") {
        return MessageState::Pending;
    }
    if (value == "SENT") {
        return MessageState::Sent;
    }
    if (value == "DELIVERED") {
        return MessageState::Delivered;
    }
    if (value == "FAILED") {
        return MessageState::Failed;
    }
    return MessageState::Unknown;
}

} // namespace

const char* describe(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "ok";
        case ErrorCode::InvalidArgument: return "invalid argument";
        case ErrorCode::Transport: return "transport error";
        case ErrorCode::Timeout: return "timeout";
        case ErrorCode::Rejected: return "rejected by daemon";
        case ErrorCode::Protocol: return "unexpected daemon reply";
        case ErrorCode::NotFound: return "message not found";
        case ErrorCode::Storage: return "storage error";
        case ErrorCode::Unsupported: return "not supported by the daemon";
    }
    return "unknown error";
}

std::string make_local_id() {
    std::random_device rd;
    std::mt19937_64 generator(
        (static_cast<std::uint64_t>(rd()) << 32) ^ rd()
    );
    std::uniform_int_distribution<std::uint64_t> distribution;

    std::ostringstream out;
    out << std::hex << distribution(generator) << distribution(generator);
    return out.str();
}

struct Client::Impl {
    Config config;
    std::unordered_map<std::string, Submission> tracked;
    DeliveryCallback callback;
    std::chrono::milliseconds poll_interval{1000};
    std::atomic<bool> stop{false};
    std::condition_variable wakeup;
    std::mutex mutex;
    std::thread worker;

    explicit Impl(Config value) : config(std::move(value)) {}

    ~Impl() {
        stop.store(true);
        wakeup.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }

    StatusResult query_status(const Submission& submission,
                              Clock::time_point deadline) {
        StatusResult result;

        if (!valid_message_id(submission.local_id)) {
            result.error = ErrorCode::InvalidArgument;
            result.detail = "invalid submission id";
            return result;
        }

        const std::string request =
            std::string(kProtocolPrefix)
            + "{\"cmd\":\"status\",\"id\":\""
            + json_escape(submission.local_id) + "\"}";

        std::string reply;
        std::string detail;
        const ErrorCode error = perform_request(
            config.socket_path, request, deadline, reply, detail
        );
        if (error != ErrorCode::Ok) {
            result.error = error;
            result.detail = detail;
            return result;
        }

        if (reply.compare(0, std::strlen(kProtocolPrefix), kProtocolPrefix) != 0) {
            result.error = ErrorCode::Protocol;
            result.detail = "daemon does not speak protocol v2";
            return result;
        }

        const std::string body = reply.substr(std::strlen(kProtocolPrefix));

        bool ok = false;
        if (!json_get_bool(body, "ok", ok)) {
            result.error = ErrorCode::Protocol;
            result.detail = "malformed status reply";
            return result;
        }

        if (!ok) {
            std::string code;
            json_get_string(body, "error", code);
            json_get_string(body, "detail", result.detail);
            result.error = map_daemon_error(code);
            return result;
        }

        std::string status;
        json_get_string(body, "status", status);
        result.status.state = parse_state(status);
        json_get_int(body, "retry_count", result.status.retry_count);
        json_get_string(body, "last_error", result.status.last_error);
        result.error = ErrorCode::Ok;
        return result;
    }

    void start_polling() {
        std::lock_guard<std::mutex> lock(mutex);
        if (worker.joinable()) {
            return;
        }
        worker = std::thread([this] { poll_loop(); });
    }

    void poll_loop() {
        while (!stop.load()) {
            std::vector<Submission> snapshot;
            {
                std::lock_guard<std::mutex> lock(mutex);
                snapshot.reserve(tracked.size());
                for (const auto& entry : tracked) {
                    snapshot.push_back(entry.second);
                }
            }

            for (const auto& submission : snapshot) {
                const StatusResult result = query_status(
                    submission, Clock::now() + poll_interval
                );

                if (result.error == ErrorCode::NotFound) {
                    std::lock_guard<std::mutex> lock(mutex);
                    tracked.erase(submission.local_id);
                    continue;
                }
                if (result.error != ErrorCode::Ok) {
                    continue;
                }

                const bool final = result.status.state == MessageState::Sent
                                || result.status.state == MessageState::Delivered
                                || result.status.state == MessageState::Failed;

                DeliveryCallback current;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (final) {
                        tracked.erase(submission.local_id);
                    }
                    current = callback;
                }

                if (final && current) {
                    current(submission, result.status.state, result.status.last_error);
                }
            }

            std::unique_lock<std::mutex> lock(mutex);
            wakeup.wait_for(lock, poll_interval, [this] { return stop.load(); });
        }
    }
};

Client::Client(Config config)
    : impl_(new Impl(std::move(config))) {
    if (impl_->config.socket_path.empty()) {
        impl_->config.socket_path = env_value("DTN_EDGE_SOCKET");
    }
    if (impl_->config.socket_path.empty()) {
        impl_->config.socket_path = "/tmp/dtn_edge.sock";
    }
    if (impl_->config.default_timeout.count() <= 0) {
        impl_->config.default_timeout = std::chrono::milliseconds{5000};
    }
}

Client::~Client() = default;

SubmitResult Client::submit(std::string_view payload, const SubmitOptions& options) {
    SubmitResult result;

    if (payload.empty()) {
        result.error = ErrorCode::InvalidArgument;
        result.detail = "payload is empty";
        return result;
    }
    if (payload.size() > kMaxPayloadSize) {
        result.error = ErrorCode::InvalidArgument;
        result.detail = "payload exceeds the 1 MiB protocol limit";
        return result;
    }

    result.submission.local_id = options.client_id.empty()
        ? make_local_id()
        : options.client_id;

    if (!valid_message_id(result.submission.local_id)) {
        result.error = ErrorCode::InvalidArgument;
        result.detail = "invalid client id";
        result.submission = {};
        return result;
    }

    const auto timeout = effective_timeout(
        options.timeout, impl_->config.default_timeout
    );
    const auto deadline = Clock::now() + timeout;

    const std::string request =
        std::string(kProtocolPrefix)
        + "{\"cmd\":\"submit\",\"id\":\""
        + json_escape(result.submission.local_id)
        + "\",\"priority\":" + std::to_string(options.priority)
        + ",\"payload\":\"" + json_escape(std::string(payload)) + "\"}";

    std::string reply;
    std::string detail;
    const ErrorCode error = perform_request(
        impl_->config.socket_path, request, deadline, reply, detail
    );
    if (error != ErrorCode::Ok) {
        result.error = error;
        result.detail = detail;
        return result;
    }

    // A bare "OK" means the peer stored the DTN/2 request itself as a v1
    // message: the payload was NOT stored as intended. Refuse it instead of
    // reporting a false success.
    if (reply == "OK") {
        result.submission = {};
        result.error = ErrorCode::Unsupported;
        result.detail =
            "daemon only speaks protocol v1; upgrade it to use libdtn v2";
        return result;
    }

    if (reply.compare(0, std::strlen(kProtocolPrefix), kProtocolPrefix) != 0) {
        result.submission = {};
        result.error = ErrorCode::Protocol;
        result.detail = reply == "ERROR"
            ? "daemon did not persist the message"
            : "unexpected daemon reply: " + reply;
        if (reply == "ERROR") {
            result.error = ErrorCode::Rejected;
        }
        return result;
    }

    const std::string body = reply.substr(std::strlen(kProtocolPrefix));

    bool ok = false;
    if (!json_get_bool(body, "ok", ok)) {
        result.submission = {};
        result.error = ErrorCode::Protocol;
        result.detail = "malformed submit reply";
        return result;
    }

    if (!ok) {
        std::string code;
        json_get_string(body, "error", code);
        json_get_string(body, "detail", result.detail);
        result.submission = {};
        result.error = map_daemon_error(code);
        return result;
    }

    std::string server_id;
    json_get_string(body, "id", server_id);
    if (!server_id.empty()) {
        result.submission.local_id = server_id;
    }

    json_get_bool(body, "duplicate", result.duplicate);
    result.error = ErrorCode::Ok;

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->tracked[result.submission.local_id] = result.submission;
    }
    impl_->wakeup.notify_all();
    return result;
}

StatusResult Client::status(const Submission& submission,
                            std::chrono::milliseconds timeout) {
    const auto effective = effective_timeout(
        timeout, impl_->config.default_timeout
    );
    return impl_->query_status(submission, Clock::now() + effective);
}

HealthResult Client::health(std::chrono::milliseconds timeout) {
    HealthResult result;

    const auto effective = effective_timeout(
        timeout, impl_->config.default_timeout
    );
    const auto deadline = Clock::now() + effective;

    const std::string request =
        std::string(kProtocolPrefix) + "{\"cmd\":\"health\"}";

    std::string reply;
    std::string detail;
    const ErrorCode error = perform_request(
        impl_->config.socket_path, request, deadline, reply, detail
    );
    if (error != ErrorCode::Ok) {
        result.error = error;
        result.detail = detail;
        return result;
    }

    result.health.daemon_reachable = true;

    if (reply.compare(0, std::strlen(kProtocolPrefix), kProtocolPrefix) != 0) {
        result.error = ErrorCode::Unsupported;
        result.detail = "daemon does not speak protocol v2";
        return result;
    }

    const std::string body = reply.substr(std::strlen(kProtocolPrefix));

    bool ok = false;
    if (!json_get_bool(body, "ok", ok)) {
        result.error = ErrorCode::Protocol;
        result.detail = "malformed health reply";
        return result;
    }
    if (!ok) {
        result.error = ErrorCode::Rejected;
        json_get_string(body, "detail", result.detail);
        return result;
    }

    bool storage_ok = false;
    if (json_get_bool(body, "storage", storage_ok)) {
        result.health.storage_ok = storage_ok;
    }

    const std::size_t links_key = body.find("\"links\"");
    if (links_key != std::string::npos) {
        std::size_t pos = body.find('[', links_key);
        if (pos != std::string::npos) {
            ++pos;
            while (pos < body.size()) {
                while (pos < body.size() &&
                       std::isspace(static_cast<unsigned char>(body[pos]))) {
                    ++pos;
                }
                if (pos >= body.size() || body[pos] == ']') {
                    break;
                }
                if (body[pos] == '"') {
                    std::string link;
                    if (!parse_json_string(body, pos, link)) {
                        break;
                    }
                    result.health.links.push_back(link);
                }
                while (pos < body.size() && body[pos] != ',' && body[pos] != ']') {
                    ++pos;
                }
                if (pos < body.size() && body[pos] == ',') {
                    ++pos;
                }
            }
        }
    }

    result.health.link_ok = !result.health.links.empty();
    result.error = ErrorCode::Ok;
    return result;
}

StatsResult Client::stats(std::chrono::milliseconds timeout) {
    StatsResult result;

    const auto effective = effective_timeout(
        timeout, impl_->config.default_timeout
    );
    const auto deadline = Clock::now() + effective;

    const std::string request =
        std::string(kProtocolPrefix) + "{\"cmd\":\"stats\"}";

    std::string reply;
    std::string detail;
    const ErrorCode error = perform_request(
        impl_->config.socket_path, request, deadline, reply, detail
    );
    if (error != ErrorCode::Ok) {
        result.error = error;
        result.detail = detail;
        return result;
    }

    if (reply.compare(0, std::strlen(kProtocolPrefix), kProtocolPrefix) != 0) {
        result.error = ErrorCode::Unsupported;
        result.detail = "daemon does not speak protocol v2";
        return result;
    }

    const std::string body = reply.substr(std::strlen(kProtocolPrefix));

    bool ok = false;
    if (!json_get_bool(body, "ok", ok)) {
        result.error = ErrorCode::Protocol;
        result.detail = "malformed stats reply";
        return result;
    }
    if (!ok) {
        result.error = ErrorCode::Rejected;
        json_get_string(body, "detail", result.detail);
        return result;
    }

    json_get_int64(body, "total", result.stats.total);
    json_get_int64(body, "pending", result.stats.pending);
    json_get_int64(body, "sent", result.stats.sent);
    json_get_int64(body, "delivered", result.stats.delivered);
    json_get_int64(body, "failed", result.stats.failed);
    json_get_int64(body, "retries", result.stats.retries);
    result.error = ErrorCode::Ok;
    return result;
}

ErrorCode Client::wait_for_delivery(const Submission& submission,
                                    std::chrono::milliseconds timeout,
                                    MessageState* final_state) {
    const auto effective = effective_timeout(
        timeout, impl_->config.default_timeout
    );
    const auto deadline = Clock::now() + effective;

    while (true) {
        const StatusResult result = impl_->query_status(submission, deadline);
        if (result.error != ErrorCode::Ok) {
            return result.error;
        }
        if (result.status.state == MessageState::Sent
            || result.status.state == MessageState::Delivered
            || result.status.state == MessageState::Failed) {
            if (final_state != nullptr) {
                *final_state = result.status.state;
            }
            return ErrorCode::Ok;
        }

        const auto now = Clock::now();
        if (now >= deadline) {
            return ErrorCode::Timeout;
        }

        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - now
        ).count();
        const auto sleep_ms = std::min<long long>(remaining, 100);
        if (sleep_ms > 0) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(sleep_ms)
            );
        }
    }
}

void Client::set_delivery_callback(DeliveryCallback callback,
                                   std::chrono::milliseconds poll_interval) {
    bool has_callback = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->callback = std::move(callback);
        if (poll_interval.count() > 0) {
            impl_->poll_interval = poll_interval;
        }
        has_callback = static_cast<bool>(impl_->callback);
    }
    if (has_callback) {
        impl_->start_polling();
    }
}

std::string Client::upstream_protocol() const {
    // Prefer the daemon's priority list (DTN_EDGE_PROTOCOLS); the first
    // transport in that list is the one the daemon tries first.
    const std::string configured = env_value("DTN_EDGE_PROTOCOLS");
    if (!configured.empty()) {
        const std::size_t start = configured.find_first_not_of(", \t");
        if (start != std::string::npos) {
            const std::size_t end = configured.find_first_of(", \t", start);
            return configured.substr(start, end - start);
        }
    }

    // Backwards-compatible single-protocol mirror.
    std::string protocol = env_value("DTN_EDGE_PROTOCOL");
    return protocol.empty() ? "mqtt" : protocol;
}

const std::string& Client::socket_path() const noexcept {
    return impl_->config.socket_path;
}

} // namespace dtn


// ---------------------------------------------------------------------------
// Flat call API (FreeRTOS style)
// ---------------------------------------------------------------------------

dtn_client_t* dtn_client_open(const dtn_config_t& config) {
    return new dtn::Client(config);
}

void dtn_client_close(dtn_client_t* client) {
    delete client;
}

dtn_submit_result_t dtn_send(dtn_client_t* client,
                             std::string_view payload,
                             const dtn_submit_options_t& options) {
    dtn_submit_result_t result;
    if (client == nullptr) {
        result.error = dtn::ErrorCode::InvalidArgument;
        result.detail = "client handle is null";
        return result;
    }
    return client->submit(payload, options);
}

dtn_status_result_t dtn_get_status(dtn_client_t* client,
                                   const dtn_submission_t& submission,
                                   std::chrono::milliseconds timeout) {
    dtn_status_result_t result;
    if (client == nullptr) {
        result.error = dtn::ErrorCode::InvalidArgument;
        result.detail = "client handle is null";
        return result;
    }
    return client->status(submission, timeout);
}

dtn_health_result_t dtn_get_health(dtn_client_t* client,
                                   std::chrono::milliseconds timeout) {
    dtn_health_result_t result;
    if (client == nullptr) {
        result.error = dtn::ErrorCode::InvalidArgument;
        result.detail = "client handle is null";
        return result;
    }
    return client->health(timeout);
}

dtn_stats_result_t dtn_get_stats(dtn_client_t* client,
                                 std::chrono::milliseconds timeout) {
    dtn_stats_result_t result;
    if (client == nullptr) {
        result.error = dtn::ErrorCode::InvalidArgument;
        result.detail = "client handle is null";
        return result;
    }
    return client->stats(timeout);
}

dtn_status_t dtn_wait_delivery(dtn_client_t* client,
                               const dtn_submission_t& submission,
                               std::chrono::milliseconds timeout,
                               dtn_message_state_t* final_state) {
    if (client == nullptr) {
        return dtn::ErrorCode::InvalidArgument;
    }
    return client->wait_for_delivery(submission, timeout, final_state);
}

void dtn_set_delivery_callback(dtn_client_t* client,
                               dtn_delivery_callback_t callback,
                               std::chrono::milliseconds poll_interval) {
    if (client != nullptr) {
        client->set_delivery_callback(std::move(callback), poll_interval);
    }
}

std::string dtn_upstream_protocol(const dtn_client_t* client) {
    if (client == nullptr) {
        return {};
    }
    return client->upstream_protocol();
}
