// Minimal application example using the flat, FreeRTOS-style call API.
#include "dtn/client.hpp"

#include <chrono>
#include <iostream>

namespace {

const char* state_name(dtn_message_state_t state) {
    switch (state) {
        case dtn::MessageState::Pending: return "PENDING";
        case dtn::MessageState::Sent:    return "SENT";
        case dtn::MessageState::Failed:  return "FAILED";
        default:                         return "UNKNOWN";
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "Usage: " << argv[0] << " <payload>\n";
        return 2;
    }

    dtn_client_t* client = dtn_client_open();
    if (client == nullptr) {
        std::cerr << "Unable to create DTN client\n";
        return 1;
    }

    dtn_submit_options_t options;
    options.client_id = "example-reading-1";
    options.priority = 5;

    const dtn_submit_result_t result = dtn_send(client, argv[1], options);
    if (result.error != DTN_OK) {
        std::cerr << dtn::describe(result.error) << ": " << result.detail << '\n';
        dtn_client_close(client);
        return 1;
    }

    std::cout << "Accepted, id: " << result.submission.local_id
              << ", duplicate: " << (result.duplicate ? "true" : "false")
              << ", upstream protocol: " << dtn_upstream_protocol(client) << '\n';

    const dtn_status_result_t status = dtn_get_status(
        client, result.submission, std::chrono::milliseconds{1000}
    );
    if (status.error == DTN_OK) {
        std::cout << "Status: " << state_name(status.status.state)
                  << ", retries: " << status.status.retry_count << '\n';
    }

    const dtn_stats_result_t stats = dtn_get_stats(client);
    if (stats.error == DTN_OK) {
        std::cout << "Spool: total=" << stats.stats.total
                  << " pending=" << stats.stats.pending
                  << " sent=" << stats.stats.sent
                  << " failed=" << stats.stats.failed << '\n';
    }

    dtn_client_close(client);
    return 0;
}
