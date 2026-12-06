#include "dtn_edge/data_acquisition.hpp"
#include "dtn_edge/message_manager.hpp"
#include "dtn_edge/storage.hpp"
#include "dtn_edge/queue_manager.hpp"
#include "dtn_edge/network_manager.hpp"
#include "dtn_edge/http_manager.hpp"
#include "dtn_edge/mqtt_manager.hpp"
#include "dtn_edge/transport.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

// Mis a 1 par le gestionnaire de signal (async-signal-safe).
volatile std::sig_atomic_t g_stop = 0;

extern "C" void on_signal(int) {
    g_stop = 1;
}

bool should_stop() {
    return g_stop != 0;
}

constexpr std::size_t kMaxPayloadSize = 1024 * 1024;

// Meme resolution que libdtn : DTN_EDGE_SOCKET, sinon le chemin par defaut.
std::string socket_path()
{
    if (const char* configured = std::getenv("DTN_EDGE_SOCKET")) {
        if (*configured != '\0') {
            return configured;
        }
    }
    return "/tmp/dtn_edge.sock";
}

std::string env_or(const char* name, const std::string& fallback)
{
    if (const char* value = std::getenv(name)) {
        if (*value != '\0') {
            return value;
        }
    }
    return fallback;
}

int env_int_or(const char* name, int fallback)
{
    if (const char* value = std::getenv(name)) {
        try {
            return std::stoi(value);
        }
        catch (const std::exception&) {
            std::cerr << "Valeur invalide pour " << name
                      << ", utilisation de " << fallback << std::endl;
        }
    }
    return fallback;
}

// "mqtt,http,tcp" -> {"mqtt", "http", "tcp"}
std::vector<std::string> parse_protocols(const std::string& value)
{
    std::vector<std::string> protocols;
    std::string current;

    for (char c : value) {
        if (c == ',' || c == ' ' || c == '\t') {
            if (!current.empty()) {
                protocols.push_back(current);
                current.clear();
            }
        }
        else {
            current += c;
        }
    }

    if (!current.empty()) {
        protocols.push_back(current);
    }

    return protocols;
}

// Attente interruptible : reactif a SIGINT/SIGTERM.
void sleep_interruptible(std::chrono::milliseconds duration)
{
    const auto deadline = std::chrono::steady_clock::now() + duration;

    while (!should_stop() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// ---------------------------------------------------------------------------
// Petits utilitaires JSON (protocole v2), sans dependance externe.
// ---------------------------------------------------------------------------

bool parse_json_string(const std::string& text, std::size_t& pos, std::string& out)
{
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
                         std::size_t& pos)
{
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
                     std::string& out)
{
    std::size_t pos = 0;
    return json_value_position(json, key, pos)
        && parse_json_string(json, pos, out);
}

bool json_get_int(const std::string& json,
                  const std::string& key,
                  int& out)
{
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

    long long value = 0;
    while (pos < json.size() &&
           std::isdigit(static_cast<unsigned char>(json[pos]))) {
        value = value * 10 + (json[pos] - '0');
        ++pos;
    }

    out = static_cast<int>(negative ? -value : value);
    return true;
}

std::string v2_error(const std::string& code,
                     const std::string& detail = "")
{
    std::string out = "DTN/2 {\"ok\":false,\"error\":\""
                    + MessageManager::json_escape(code) + "\"";

    if (!detail.empty()) {
        out += ",\"detail\":\"" + MessageManager::json_escape(detail) + "\"";
    }

    out += "}";
    return out;
}

std::string v2_submit_ok(const Message& message, bool duplicate)
{
    return "DTN/2 {\"ok\":true,\"id\":\""
         + MessageManager::json_escape(message.id)
         + "\",\"status\":\"" + MessageManager::json_escape(message.status)
         + "\",\"duplicate\":" + (duplicate ? "true" : "false") + "}";
}

std::string v2_status_ok(const Message& message)
{
    return "DTN/2 {\"ok\":true,\"id\":\""
         + MessageManager::json_escape(message.id)
         + "\",\"status\":\"" + MessageManager::json_escape(message.status)
         + "\",\"retry_count\":" + std::to_string(message.retry_count)
         + ",\"priority\":" + std::to_string(message.priority)
         + ",\"last_error\":\"" + MessageManager::json_escape(message.last_error)
         + "\"}";
}

bool valid_message_id(const std::string& id)
{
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

} // namespace

int main(int argc, char* argv[])
{
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGPIPE, SIG_IGN);

    try
    {
        // Ordre de priorite des transports : argument CLI, puis
        // DTN_EDGE_PROTOCOLS, sinon MQTT -> HTTP -> TCP.
        const std::string configured_protocols = (argc > 1)
            ? std::string(argv[1])
            : env_or("DTN_EDGE_PROTOCOLS", "mqtt,http,tcp");

        const std::vector<std::string> protocols =
            parse_protocols(configured_protocols);

        const int max_retries = std::max(1, env_int_or("DTN_EDGE_MAX_RETRIES", 10));
        const int backoff_ms = std::max(1, env_int_or("DTN_EDGE_BACKOFF_MS", 2000));

        // 1. Initialiser les modules
        Storage storage(env_or("DTN_EDGE_DB_PATH", "dtn_edge.db"));
        MessageManager message_manager;
        QueueManager queue_manager(storage);

        // 2. Construire la liste ordonnee des transports avec repli
        TransportManager transports;

        for (const std::string& protocol : protocols) {
            if (protocol == "http") {
                transports.add(std::make_shared<HttpManager>(
                    env_or("DTN_EDGE_HTTP_HOST", "127.0.0.1"),
                    env_int_or("DTN_EDGE_HTTP_PORT", 8000),
                    env_or("DTN_EDGE_HTTP_ENDPOINT", "/messages"),
                    3
                ));
            }
            else if (protocol == "mqtt") {
                transports.add(std::make_shared<MqttManager>(
                    env_or("DTN_EDGE_MQTT_HOST", "127.0.0.1"),
                    env_int_or("DTN_EDGE_MQTT_PORT", 1883),
                    env_or("DTN_EDGE_MQTT_TOPIC", "dtn/edge/messages"),
                    env_or("DTN_EDGE_MQTT_CLIENT_ID", ""),
                    60,
                    3
                ));
            }
            else if (protocol == "tcp") {
                transports.add(std::make_shared<NetworkManager>(
                    env_or("DTN_EDGE_TCP_HOST", "127.0.0.1"),
                    env_int_or("DTN_EDGE_TCP_PORT", 9000),
                    3
                ));
            }
            else {
                std::cerr << "Transport inconnu ignore : "
                          << protocol << std::endl;
            }
        }

        if (transports.empty()) {
            throw std::runtime_error("Aucun transport valide configure");
        }

        // 3. Demarrer Data Acquisition dans un thread.
        //    Le handler v2 traite submit/status/health/stats ; les lignes
        //    brutes (v1) continuent de passer par le callback historique.
        DataAcquisition acquisition(
            socket_path(),

            [&](const std::string& payload) -> bool
            {
                Message message = message_manager.create(payload);

                if (storage.insert(message))
                {
                    std::cout << "Message enregistre : "
                              << message.id << std::endl;
                    return true;
                }

                std::cerr << "Erreur SQLite" << std::endl;
                return false;
            },

            [&](const std::string& line) -> std::string
            {
                const std::string prefix = "DTN/2 ";
                if (line.compare(0, prefix.size(), prefix) != 0) {
                    return v2_error("protocol", "missing DTN/2 prefix");
                }

                const std::string body = line.substr(prefix.size());

                std::string command;
                if (!json_get_string(body, "cmd", command) || command.empty()) {
                    return v2_error("invalid_argument", "missing cmd");
                }

                // --- submit ---
                if (command == "submit") {
                    std::string payload;
                    std::string requested_id;
                    int priority = 0;

                    if (!json_get_string(body, "payload", payload)) {
                        return v2_error("invalid_argument", "missing payload");
                    }
                    if (payload.empty() || payload.size() > kMaxPayloadSize) {
                        return v2_error("invalid_argument", "invalid payload size");
                    }

                    json_get_string(body, "id", requested_id);
                    json_get_int(body, "priority", priority);

                    if (!requested_id.empty() && !valid_message_id(requested_id)) {
                        return v2_error("invalid_argument", "invalid id");
                    }

                    Message message = message_manager.create(payload, priority);
                    if (!requested_id.empty()) {
                        message.id = requested_id;
                    }

                    const InsertOutcome outcome = storage.insert_unique(message);

                    if (outcome == InsertOutcome::Error) {
                        return v2_error("storage", "SQLite insert failed");
                    }

                    const bool duplicate = (outcome == InsertOutcome::Duplicate);

                    if (duplicate) {
                        Message existing = message;
                        if (storage.get(message.id, existing)) {
                            message = existing;
                        }
                    }
                    else {
                        std::cout << "Message enregistre : "
                                  << message.id << std::endl;
                    }

                    return v2_submit_ok(message, duplicate);
                }

                // --- status ---
                if (command == "status") {
                    std::string id;
                    if (!json_get_string(body, "id", id) || id.empty()) {
                        return v2_error("invalid_argument", "missing id");
                    }

                    Message message;
                    if (!storage.get(id, message)) {
                        return v2_error("not_found", "unknown message id");
                    }

                    return v2_status_ok(message);
                }

                // --- health ---
                if (command == "health") {
                    const StorageStats counters = storage.stats();

                    std::string links = "[";
                    for (std::size_t i = 0; i < protocols.size(); ++i) {
                        if (i > 0) {
                            links += ",";
                        }
                        links += "\"" + MessageManager::json_escape(protocols[i]) + "\"";
                    }
                    links += "]";

                    return "DTN/2 {\"ok\":true,\"storage\":"
                         + std::string(storage.healthy() ? "true" : "false")
                         + ",\"links\":" + links
                         + ",\"queue\":{\"total\":" + std::to_string(counters.total)
                         + ",\"pending\":" + std::to_string(counters.pending)
                         + ",\"sent\":" + std::to_string(counters.sent)
                         + ",\"failed\":" + std::to_string(counters.failed)
                         + "}}";
                }

                // --- stats ---
                if (command == "stats") {
                    const StorageStats counters = storage.stats();

                    return "DTN/2 {\"ok\":true,\"total\":"
                         + std::to_string(counters.total)
                         + ",\"pending\":" + std::to_string(counters.pending)
                         + ",\"sent\":" + std::to_string(counters.sent)
                         + ",\"failed\":" + std::to_string(counters.failed)
                         + ",\"retries\":" + std::to_string(counters.retries)
                         + "}";
                }

                return v2_error("unknown_command", command);
            }
        );

        std::thread acquisition_thread(
            [&acquisition]()
            {
                try
                {
                    acquisition.run();
                }
                catch (const std::exception& e)
                {
                    std::cerr << "Erreur Data Acquisition : "
                              << e.what() << std::endl;
                }
            }
        );

        std::cout << "DTN-Edge demarre, ordre des transports : "
                  << configured_protocols
                  << " (max retries: " << max_retries
                  << ", backoff: " << backoff_ms << " ms)" << std::endl;

        // 4. Boucle de transmission : essaie les transports dans l'ordre.
        // Le backoff compte des *tours* consecutifs sans succes, pas des
        // messages : sinon un lot de 5 echecs ferait bondir l'attente et
        // retarderait inutilement les messages neufs.
        int consecutive_failed_rounds = 0;

        while (!should_stop())
        {
            // Recuperer les messages PENDING
            std::vector<Message> messages =
                queue_manager.next_batch(5);

            bool any_success = false;
            bool any_failure = false;

            for (const Message& message : messages)
            {
                if (should_stop()) {
                    break;
                }

                std::cout << "Envoi du message : "
                          << message.id << std::endl;

                // Premier transport qui confirme l'ACK gagne, sinon repli.
                const std::string used = transports.send(message);

                if (!used.empty())
                {
                    storage.mark_sent(message.id);
                    any_success = true;

                    std::cout << "Message SENT via " << used << " : "
                              << message.id << std::endl;
                }
                else
                {
                    const int next_retry = message.retry_count + 1;

                    if (next_retry >= max_retries)
                    {
                        storage.mark_failed(
                            message.id,
                            "Nombre maximal de tentatives atteint"
                        );

                        std::cout << "Message FAILED : "
                                  << message.id << std::endl;
                    }
                    else
                    {
                        storage.mark_retry(
                            message.id,
                            "Aucun transport n'a confirme l'ACK"
                        );

                        std::cout << "Message conserve en PENDING : "
                                  << message.id << std::endl;
                    }

                    any_failure = true;
                }
            }

            if (any_success) {
                consecutive_failed_rounds = 0;
            }
            else if (any_failure) {
                ++consecutive_failed_rounds;
            }
            else {
                // File vide : aucun backoff a conserver.
                consecutive_failed_rounds = 0;
            }

            if (should_stop()) {
                break;
            }

            // Attente courte quand la file est vide, repli exponentiel
            // (base -> base*2 -> ... plafonne a 60 s) apres un echec.
            int delay_ms = 200;
            if (consecutive_failed_rounds > 0) {
                const int exponent = std::min(consecutive_failed_rounds - 1, 5);
                const long long candidate =
                    static_cast<long long>(backoff_ms) * (1 << exponent);
                delay_ms = static_cast<int>(
                    std::min<long long>(60000, candidate)
                );
            }

            sleep_interruptible(std::chrono::milliseconds(delay_ms));
        }

        std::cout << "Arret demande, fermeture..." << std::endl;
        acquisition.stop();

        if (acquisition_thread.joinable()) {
            acquisition_thread.join();
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << "Erreur principale : "
                  << e.what() << std::endl;
        return 1;
    }

    return 0;
}
