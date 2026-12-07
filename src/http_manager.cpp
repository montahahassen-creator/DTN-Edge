#include "dtn_edge/http_manager.hpp"
#include "dtn_edge/log.hpp"
#include "dtn_edge/message_manager.hpp"

#if __has_include(<curl/curl.h>)
#include <curl/curl.h>
#elif __has_include(<curl.h>)
#include <curl.h>
#else
#include <curl/curl.h>
#endif

#include <cctype>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace {

constexpr std::size_t kMaxResponseBytes = 1024 * 1024;

struct ResponseBuffer {
    std::string data;
};

// Fonction callback utilisée par libcurl pour stocker le corps de la réponse HTTP.
// La taille est bornée : un pair hostile ne doit pas pouvoir faire grossir la
// mémoire du daemon sans limite.
size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    const std::size_t total_size = size * nmemb;
    auto* buffer = static_cast<ResponseBuffer*>(userp);

    if (buffer->data.size() + total_size > kMaxResponseBytes) {
        return 0;
    }

    buffer->data.append(static_cast<const char*>(contents), total_size);
    return total_size;
}

// Extrait un champ texte simple d'un objet JSON, sans dependance externe.
// Retourne false si la cle est absente ou si la valeur n'est pas une chaine.
bool json_string_field(const std::string& json,
                       const std::string& key,
                       std::string& value) {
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

    while (pos < json.size() &&
           std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != '"') {
        return false;
    }
    ++pos;

    value.clear();
    while (pos < json.size()) {
        const char c = json[pos++];
        if (c == '\\') {
            if (pos < json.size()) {
                value += json[pos++];
            }
            continue;
        }
        if (c == '"') {
            return true;
        }
        value += c;
    }

    return false;
}

void global_init() {
    static std::once_flag once;
    std::call_once(once, []() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    });
}

} // namespace

HttpManager::HttpManager(
    std::string host,
    int port,
    std::string endpoint,
    int timeout_seconds
)
{
    config_.host = std::move(host);
    config_.port = port;
    config_.endpoint = std::move(endpoint);
    config_.timeout_seconds = timeout_seconds;
    config_.enabled = true;

    if (config_.port < 1 || config_.port > 65535) {
        throw std::invalid_argument("Port HTTP invalide");
    }
    if (config_.timeout_seconds <= 0) {
        throw std::invalid_argument("Timeout HTTP invalide");
    }
}

HttpManager::HttpManager(const dtn::HttpConfig& config)
    : config_(config)
{
    if (config_.port < 1 || config_.port > 65535) {
        throw std::invalid_argument("Port HTTP invalide");
    }
    if (config_.timeout_seconds <= 0) {
        throw std::invalid_argument("Timeout HTTP invalide");
    }
    if (config_.endpoint.empty() || config_.endpoint.front() != '/') {
        throw std::invalid_argument("Endpoint HTTP invalide");
    }
}

bool HttpManager::send_and_wait_ack(const Message& message) {
    global_init();

    CURL* curl = curl_easy_init();
    if (!curl) {
        dtn::Logger::error("http", "cannot initialise libcurl");
        return false;
    }

    // 1. Construire l'URL complète.
    const std::string scheme = config_.tls.enabled ? "https://" : "http://";
    const std::string url =
        scheme + config_.host + ":" + std::to_string(config_.port) +
        config_.endpoint;

    // 2. Sérialiser le message en JSON.
    const std::string json_body = MessageManager::to_json(message);

    ResponseBuffer response;
    long http_code = 0;

    // 3. Configurer les headers HTTP (JSON)
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: application/json");

    // 4. Configurer les options de la requête POST
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                     static_cast<long>(json_body.size()));

    // Timeouts (connexion + transfert global) pour ne pas bloquer DTN-Edge
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                     static_cast<long>(config_.timeout_seconds));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,
                     static_cast<long>(config_.timeout_seconds));

    // Éviter les signaux sur environnement multi-thread
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    // Pas de redirection : un upstream ne doit pas détourner le message.
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L);
#if LIBCURL_VERSION_NUM >= 0x075500
    // libcurl >= 7.85.0: string form is not deprecated.
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                     static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif

    if (!config_.username.empty()) {
        const std::string credentials =
            config_.username + ":" + config_.password;
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC);
        curl_easy_setopt(curl, CURLOPT_USERPWD, credentials.c_str());
    }

    if (config_.tls.enabled) {
        // Verification is mandatory; the hostname check is configurable only
        // for controlled environments with certificate pinning at another
        // layer, never disabled implicitly.
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST,
                         config_.tls.verify_hostname ? 2L : 0L);
        if (!config_.tls.ca_file.empty()) {
            curl_easy_setopt(curl, CURLOPT_CAINFO, config_.tls.ca_file.c_str());
        }
        if (!config_.tls.cert_file.empty()) {
            curl_easy_setopt(curl, CURLOPT_SSLCERT,
                             config_.tls.cert_file.c_str());
            curl_easy_setopt(curl, CURLOPT_SSLKEY,
                             config_.tls.key_file.c_str());
        }
    }

    // 5. Récupérer la réponse
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);

    // 6. Exécuter la requête HTTP
    const CURLcode result = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    // Nettoyer les ressources cURL
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    // 7. Vérifier les erreurs réseau / timeout
    if (result != CURLE_OK) {
        dtn::Logger::warn(
            "http",
            "request failed to " + config_.host + ":" +
            std::to_string(config_.port) + ": " + curl_easy_strerror(result)
        );
        return false;
    }

    // 8. Vérifier le code de statut HTTP (200 OK ou 201 Created uniquement)
    if (http_code != 200 && http_code != 201) {
        dtn::Logger::warn(
            "http",
            "upstream returned HTTP " + std::to_string(http_code)
        );
        return false;
    }

    // 9. Vérifier strictement le JSON de réponse : {"status":"ACK","id":"<id>"}
    std::string status;
    std::string id;

    if (json_string_field(response.data, "status", status) &&
        status == "ACK" &&
        json_string_field(response.data, "id", id) &&
        id == message.id) {
        return true;
    }

    dtn::Logger::warn("http", "invalid ACK JSON or wrong message id");
    return false;
}
