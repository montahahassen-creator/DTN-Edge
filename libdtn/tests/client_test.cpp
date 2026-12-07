// Tests for the public libdtn API against a fake daemon that speaks protocol v2.
#include "dtn/client.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace {

using namespace std::chrono_literals;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            std::cerr << "FAIL " << __func__ << ":" << __LINE__                \
                      << " -- " #condition << std::endl;                       \
            return false;                                                      \
        }                                                                      \
    } while (false)

#define CHECK_RESULT(result)                                                   \
    do {                                                                       \
        const auto& checked = (result);                                        \
        if (!checked) {                                                        \
            std::cerr << "FAIL " << __func__ << ": "                           \
                      << dtn::describe(checked.error) << " -- "                \
                      << checked.detail << std::endl;                          \
            return false;                                                      \
        }                                                                      \
    } while (false)

std::string json_escape(const std::string& value) {
    std::string out;
    for (char c : value) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:   out += c; break;
        }
    }
    return out;
}

bool json_string(const std::string& json, const std::string& key, std::string& out) {
    const std::string needle = "\"" + key + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string::npos) {
        return false;
    }
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) {
        return false;
    }
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != '"') {
        return false;
    }
    ++pos;
    out.clear();
    while (pos < json.size()) {
        const char c = json[pos++];
        if (c == '\\' && pos < json.size()) {
            const char e = json[pos++];
            if (e == 'n') out += '\n';
            else if (e == 'r') out += '\r';
            else if (e == 't') out += '\t';
            else out += e;
            continue;
        }
        if (c == '"') {
            return true;
        }
        out += c;
    }
    return false;
}

bool json_int(const std::string& json, const std::string& key, int& out) {
    const std::string needle = "\"" + key + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string::npos) {
        return false;
    }
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) {
        return false;
    }
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }
    bool negative = false;
    if (pos < json.size() && json[pos] == '-') {
        negative = true;
        ++pos;
    }
    if (pos >= json.size() || !std::isdigit(static_cast<unsigned char>(json[pos]))) {
        return false;
    }
    int value = 0;
    while (pos < json.size() && std::isdigit(static_cast<unsigned char>(json[pos]))) {
        value = value * 10 + (json[pos] - '0');
        ++pos;
    }
    out = negative ? -value : value;
    return true;
}

struct Record {
    std::string payload;
    int priority{0};
    std::string status{"PENDING"};
    int retry_count{0};
    std::string last_error;
};

class FakeDaemon {
public:
    FakeDaemon(std::string path,
               bool reject_submit = false,
               bool garbage_reply = false,
               bool hold_reply = false,
               int sent_after_status_calls = 0,
               bool legacy_ok = false)
        : path_(std::move(path)),
          reject_submit_(reject_submit),
          garbage_reply_(garbage_reply),
          hold_reply_(hold_reply),
          sent_after_status_calls_(sent_after_status_calls),
          legacy_ok_(legacy_ok) {}

    ~FakeDaemon() {
        stop();
    }

    void start() {
        thread_ = std::thread([this] { serve(); });

        std::unique_lock<std::mutex> lock(mutex_);
        ready_cv_.wait(lock, [this] { return ready_; });
    }

    void stop() {
        if (stop_.exchange(true)) {
            return;
        }

        const int fd = server_fd_.load();
        if (fd >= 0) {
            ::shutdown(fd, SHUT_RDWR);
        }

        if (thread_.joinable()) {
            thread_.join();
        }
        ::unlink(path_.c_str());
    }

    std::string last_request() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_request_;
    }

    std::size_t record_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return records_.size();
    }

    Record record(const std::string& id) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = records_.find(id);
        return it == records_.end() ? Record{} : it->second;
    }

    int status_calls() const {
        return status_calls_.load();
    }

    void set_status_override(std::string status) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_override_ = std::move(status);
    }

private:
    void serve() {
        const int server = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (server < 0) {
            mark_ready();
            return;
        }

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path_.c_str(), sizeof(addr.sun_path) - 1);
        ::unlink(path_.c_str());

        if (::bind(server, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0
            || ::listen(server, 8) < 0) {
            ::close(server);
            mark_ready();
            return;
        }

        server_fd_.store(server);
        mark_ready();

        while (!stop_.load()) {
            pollfd pfd{server, POLLIN, 0};
            const int rc = ::poll(&pfd, 1, 50);
            if (rc < 0) {
                continue;
            }
            if (rc == 0) {
                continue;
            }

            const int client = ::accept(server, nullptr, nullptr);
            if (client < 0) {
                continue;
            }

            handle(client);
            ::close(client);
        }

        server_fd_.store(-1);
        ::close(server);
    }

    void mark_ready() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ready_ = true;
        }
        ready_cv_.notify_all();
    }

    void handle(int client) {
        std::string line;
        char buffer[512];

        while (line.find('\n') == std::string::npos) {
            const ssize_t n = ::recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                return;
            }
            line.append(buffer, static_cast<std::size_t>(n));
        }
        line = line.substr(0, line.find('\n'));

        {
            std::lock_guard<std::mutex> lock(mutex_);
            last_request_ = line;
        }

        if (hold_reply_) {
            std::this_thread::sleep_for(300ms);
            return;
        }
        if (garbage_reply_) {
            const std::string response = "WAT\n";
            ::send(client, response.data(), response.size(), MSG_NOSIGNAL);
            return;
        }
        if (legacy_ok_) {
            const std::string response = "OK\n";
            ::send(client, response.data(), response.size(), MSG_NOSIGNAL);
            return;
        }

        const std::string prefix = "DTN/2 ";
        std::string response;

        if (line.compare(0, prefix.size(), prefix) != 0) {
            response = "ERROR";
        }
        else {
            response = process(line.substr(prefix.size()));
        }

        response += "\n";
        ::send(client, response.data(), response.size(), MSG_NOSIGNAL);
    }

    std::string process(const std::string& body) {
        std::string command;
        if (!json_string(body, "cmd", command)) {
            return "DTN/2 {\"ok\":false,\"error\":\"invalid_argument\"}";
        }

        if (command == "submit") {
            std::string id;
            std::string payload;
            int priority = 0;
            json_string(body, "id", id);
            json_string(body, "payload", payload);
            json_int(body, "priority", priority);

            if (reject_submit_) {
                return "DTN/2 {\"ok\":false,\"error\":\"storage\"}";
            }

            bool duplicate = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto it = records_.find(id);
                if (it != records_.end()) {
                    duplicate = true;
                }
                else {
                    Record record;
                    record.payload = payload;
                    record.priority = priority;
                    records_[id] = record;
                }
            }

            return "DTN/2 {\"ok\":true,\"id\":\"" + json_escape(id)
                 + "\",\"status\":\"PENDING\",\"duplicate\":"
                 + (duplicate ? "true" : "false") + "}";
        }

        if (command == "status") {
            std::string id;
            json_string(body, "id", id);

            Record record;
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto it = records_.find(id);
                if (it != records_.end()) {
                    record = it->second;
                    found = true;
                }
            }

            if (!found) {
                return "DTN/2 {\"ok\":false,\"error\":\"not_found\"}";
            }

            const int calls = status_calls_.fetch_add(1) + 1;

            std::string override_status;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                override_status = status_override_;
            }

            const std::string status = !override_status.empty()
                ? override_status
                : ((sent_after_status_calls_ > 0 && calls < sent_after_status_calls_)
                    ? "PENDING"
                    : "SENT");

            return "DTN/2 {\"ok\":true,\"id\":\"" + json_escape(id)
                 + "\",\"status\":\"" + status + "\",\"retry_count\":"
                 + std::to_string(record.retry_count)
                 + ",\"priority\":" + std::to_string(record.priority)
                 + ",\"last_error\":\"\"}";
        }

        if (command == "health") {
            return "DTN/2 {\"ok\":true,\"storage\":true,"
                   "\"links\":[\"mqtt\",\"http\"],"
                   "\"queue\":{\"total\":0,\"pending\":0,\"sent\":0,\"failed\":0}}";
        }

        if (command == "stats") {
            long long pending = 0;
            long long delivered = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                pending = static_cast<long long>(records_.size());
                if (status_override_ == "DELIVERED") {
                    delivered = pending;
                }
            }
            return "DTN/2 {\"ok\":true,\"total\":" + std::to_string(pending)
                 + ",\"pending\":" + std::to_string(pending)
                 + ",\"sent\":0,\"delivered\":" + std::to_string(delivered)
                 + ",\"failed\":0,\"retries\":0}";
        }

        return "DTN/2 {\"ok\":false,\"error\":\"unknown_command\"}";
    }

    std::string path_;
    bool reject_submit_;
    bool garbage_reply_;
    bool hold_reply_;
    int sent_after_status_calls_;
    bool legacy_ok_;

    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<int> server_fd_{-1};
    std::atomic<int> status_calls_{0};

    mutable std::mutex mutex_;
    std::condition_variable ready_cv_;
    bool ready_{false};
    std::string last_request_;
    std::map<std::string, Record> records_;
    std::string status_override_;
};

std::string next_socket_path(int index) {
    return "/tmp/dtn_libdtn_test_" + std::to_string(::getpid()) + "_"
         + std::to_string(index) + ".sock";
}

dtn::Config config_for(const std::string& path) {
    dtn::Config config;
    config.socket_path = path;
    config.default_timeout = 1500ms;
    return config;
}

bool test_submit_ok() {
    const auto path = next_socket_path(1);
    FakeDaemon daemon(path);
    daemon.start();

    dtn::Client client(config_for(path));
    dtn::SubmitOptions options;
    options.client_id = "reading-1";
    options.priority = 3;

    const auto result = client.submit("temperature=21.5", options);

    CHECK_RESULT(result);
    CHECK(result.error == dtn::ErrorCode::Ok);
    CHECK(!result.duplicate);
    CHECK(result.submission.local_id == "reading-1");
    CHECK(daemon.record("reading-1").payload == "temperature=21.5");
    CHECK(daemon.record("reading-1").priority == 3);
    CHECK(daemon.last_request().rfind("DTN/2 ", 0) == 0);
    return true;
}

bool test_submit_duplicate() {
    const auto path = next_socket_path(2);
    FakeDaemon daemon(path);
    daemon.start();

    dtn::Client client(config_for(path));
    dtn::SubmitOptions options;
    options.client_id = "same-id";

    const auto first = client.submit("hello", options);
    const auto second = client.submit("hello", options);

    CHECK_RESULT(first);
    CHECK_RESULT(second);
    CHECK(!first.duplicate);
    CHECK(second.duplicate);
    CHECK(daemon.record_count() == 1);
    return true;
}

bool test_submit_rejected() {
    const auto path = next_socket_path(3);
    FakeDaemon daemon(path, true);
    daemon.start();

    dtn::Client client(config_for(path));
    const auto result = client.submit("bad reading");

    CHECK(result.error == dtn::ErrorCode::Storage);
    CHECK(result.submission.local_id.empty());
    return true;
}

bool test_submit_unexpected_reply() {
    const auto path = next_socket_path(4);
    FakeDaemon daemon(path, false, true);
    daemon.start();

    dtn::Client client(config_for(path));
    const auto result = client.submit("reading");

    CHECK(result.error == dtn::ErrorCode::Protocol);
    return true;
}

bool test_submit_legacy_daemon_rejected() {
    const auto path = next_socket_path(14);
    FakeDaemon daemon(path, false, false, false, 0, true);
    daemon.start();

    dtn::Client client(config_for(path));
    const auto result = client.submit("reading");

    // A v1 daemon would store the DTN/2 request itself; never claim success.
    CHECK(result.error == dtn::ErrorCode::Unsupported);
    CHECK(result.submission.local_id.empty());
    return true;
}

bool test_submit_timeout() {
    const auto path = next_socket_path(5);
    FakeDaemon daemon(path, false, false, true);
    daemon.start();

    dtn::Client client(config_for(path));
    dtn::SubmitOptions options;
    options.timeout = 200ms;
    const auto result = client.submit("reading", options);

    CHECK(result.error == dtn::ErrorCode::Timeout);
    return true;
}

bool test_local_validation() {
    dtn::Client client(config_for(next_socket_path(6)));

    CHECK(client.submit("").error == dtn::ErrorCode::InvalidArgument);
    CHECK(client.submit(std::string(dtn::kMaxPayloadSize + 1, 'x')).error
          == dtn::ErrorCode::InvalidArgument);

    dtn::SubmitOptions options;
    options.client_id = "bad\nid";
    CHECK(client.submit("reading", options).error == dtn::ErrorCode::InvalidArgument);
    return true;
}

bool test_status_and_wait() {
    const auto path = next_socket_path(7);
    FakeDaemon daemon(path);
    daemon.start();

    dtn::Client client(config_for(path));
    const auto submitted = client.submit("reading");
    CHECK_RESULT(submitted);

    const auto status = client.status(submitted.submission);
    CHECK(status.error == dtn::ErrorCode::Ok);
    CHECK(status.status.state == dtn::MessageState::Sent);

    dtn::MessageState state = dtn::MessageState::Unknown;
    CHECK(client.wait_for_delivery(submitted.submission, 500ms, &state)
          == dtn::ErrorCode::Ok);
    CHECK(state == dtn::MessageState::Sent);
    return true;
}

bool test_wait_pending_then_sent() {
    const auto path = next_socket_path(8);
    FakeDaemon daemon(path, false, false, false, 3);
    daemon.start();

    dtn::Client client(config_for(path));
    const auto submitted = client.submit("reading");
    CHECK_RESULT(submitted);

    dtn::MessageState state = dtn::MessageState::Unknown;
    CHECK(client.wait_for_delivery(submitted.submission, 2000ms, &state)
          == dtn::ErrorCode::Ok);
    CHECK(state == dtn::MessageState::Sent);
    CHECK(daemon.status_calls() >= 3);
    return true;
}

bool test_delivery_callback() {
    const auto path = next_socket_path(9);
    FakeDaemon daemon(path, false, false, false, 1);
    daemon.start();

    std::atomic<int> calls{0};
    std::atomic<int> state{0};

    dtn::Client client(config_for(path));

    client.set_delivery_callback(
        [&calls, &state](const dtn::Submission&,
                         dtn::MessageState value,
                         std::string_view) {
            state.store(static_cast<int>(value));
            calls.fetch_add(1);
        },
        20ms
    );

    const auto submitted = client.submit("reading");
    CHECK_RESULT(submitted);

    const auto deadline = std::chrono::steady_clock::now() + 2000ms;
    while (calls.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }

    CHECK(calls.load() >= 1);
    CHECK(state.load() == static_cast<int>(dtn::MessageState::Sent));
    return true;
}

bool test_health_and_stats() {
    const auto path = next_socket_path(10);
    FakeDaemon daemon(path);
    daemon.start();

    dtn::Client client(config_for(path));

    const auto health = client.health();
    CHECK(health.error == dtn::ErrorCode::Ok);
    CHECK(health.health.daemon_reachable);
    CHECK(health.health.storage_ok.has_value() && *health.health.storage_ok);
    CHECK(health.health.link_ok.has_value() && *health.health.link_ok);
    CHECK(health.health.links.size() == 2);

    CHECK_RESULT(client.submit("one"));
    CHECK_RESULT(client.submit("two"));

    const auto stats = client.stats();
    CHECK(stats.error == dtn::ErrorCode::Ok);
    CHECK(stats.stats.total == 2);
    CHECK(stats.stats.pending == 2);
    CHECK(stats.stats.sent == 0);
    return true;
}

bool test_delivered_state() {
    const auto path = next_socket_path(15);
    FakeDaemon daemon(path);
    daemon.set_status_override("DELIVERED");
    daemon.start();

    dtn::Client client(config_for(path));
    const auto submitted = client.submit("acknowledged");
    CHECK_RESULT(submitted);

    const auto status = client.status(submitted.submission);
    CHECK(status.error == dtn::ErrorCode::Ok);
    CHECK(status.status.state == dtn::MessageState::Delivered);

    dtn::MessageState state = dtn::MessageState::Unknown;
    CHECK(client.wait_for_delivery(submitted.submission, 500ms, &state)
          == dtn::ErrorCode::Ok);
    CHECK(state == dtn::MessageState::Delivered);

    const auto stats = client.stats();
    CHECK(stats.error == dtn::ErrorCode::Ok);
    CHECK(stats.stats.delivered == 1);
    return true;
}

bool test_health_unreachable() {
    const auto path = next_socket_path(11);
    dtn::Client client(config_for(path));
    const auto result = client.health(200ms);

    CHECK(result.error == dtn::ErrorCode::Transport);
    CHECK(!result.health.daemon_reachable);
    CHECK(!result.health.storage_ok.has_value());
    return true;
}

bool test_config_and_protocol_mirror() {
    const auto path = next_socket_path(12);
    dtn::Client client(config_for(path));
    CHECK(client.socket_path() == path);

    ::setenv("DTN_EDGE_PROTOCOLS", "http,mqtt,tcp", 1);
    CHECK(client.upstream_protocol() == "http");
    ::setenv("DTN_EDGE_PROTOCOLS", " tcp , mqtt ", 1);
    CHECK(client.upstream_protocol() == "tcp");
    ::unsetenv("DTN_EDGE_PROTOCOLS");

    ::setenv("DTN_EDGE_PROTOCOL", "http", 1);
    CHECK(client.upstream_protocol() == "http");
    ::unsetenv("DTN_EDGE_PROTOCOL");
    CHECK(client.upstream_protocol() == "mqtt");
    return true;
}

bool test_flat_api() {
    const auto path = next_socket_path(13);
    FakeDaemon daemon(path);
    daemon.start();

    dtn_config_t config;
    config.socket_path = path;
    config.default_timeout = 1500ms;

    dtn_client_t* client = dtn_client_open(config);
    CHECK(client != nullptr);

    const dtn_submit_result_t result = dtn_send(client, "flat-api reading");
    CHECK_RESULT(result);

    const dtn_submission_t submission = result.submission;
    CHECK(dtn_get_status(client, submission).error == DTN_OK);
    CHECK(dtn_wait_delivery(client, submission, 500ms) == DTN_OK);
    CHECK(dtn_get_health(client).error == DTN_OK);
    CHECK(dtn_get_stats(client).error == DTN_OK);
    CHECK(dtn_upstream_protocol(client) == "mqtt");

    dtn_client_close(client);

    CHECK(dtn_send(nullptr, "x").error == DTN_ERR_INVALID_ARGUMENT);
    CHECK(dtn_get_status(nullptr, submission).error == DTN_ERR_INVALID_ARGUMENT);
    CHECK(dtn_get_health(nullptr).error == DTN_ERR_INVALID_ARGUMENT);
    CHECK(dtn_get_stats(nullptr).error == DTN_ERR_INVALID_ARGUMENT);
    CHECK(dtn_wait_delivery(nullptr, submission, 1ms) == DTN_ERR_INVALID_ARGUMENT);
    CHECK(dtn_upstream_protocol(nullptr).empty());
    dtn_client_close(nullptr);
    return true;
}

} // namespace

int main() {
    bool ok = true;
    ok = test_submit_ok() && ok;
    ok = test_submit_duplicate() && ok;
    ok = test_submit_rejected() && ok;
    ok = test_submit_unexpected_reply() && ok;
    ok = test_submit_legacy_daemon_rejected() && ok;
    ok = test_submit_timeout() && ok;
    ok = test_local_validation() && ok;
    ok = test_status_and_wait() && ok;
    ok = test_wait_pending_then_sent() && ok;
    ok = test_delivery_callback() && ok;
    ok = test_health_and_stats() && ok;
    ok = test_delivered_state() && ok;
    ok = test_health_unreachable() && ok;
    ok = test_config_and_protocol_mirror() && ok;
    ok = test_flat_api() && ok;

    if (ok) {
        std::cout << "libdtn client tests: OK" << std::endl;
        return 0;
    }
    return 1;
}
