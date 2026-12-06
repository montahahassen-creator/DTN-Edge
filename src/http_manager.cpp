#include "dtn_edge/http_manager.hpp"
#include "dtn_edge/message_manager.hpp"

#if __has_include(<curl/curl.h>)
#include <curl/curl.h>
#elif __has_include(<curl.h>)
#include <curl.h>
#else
#include <curl/curl.h>
#endif
#include <cctype>
#include <iostream>

namespace {

// Fonction callback utilisée par libcurl pour stocker le corps de la réponse HTTP
size_t WriteCallback(void* contents, size_t size, size_t nmemb, std::string* userp) {
    size_t total_size = size * nmemb;
    userp->append(static_cast<char*>(contents), total_size);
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

} // namespace

HttpManager::HttpManager(
    std::string host,
    int port,
    std::string endpoint,
    int timeout_seconds
)
    : host_(std::move(host)),
      port_(port),
      endpoint_(std::move(endpoint)),
      timeout_seconds_(static_cast<long>(timeout_seconds)) {}

bool HttpManager::send_and_wait_ack(const Message& message) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        std::cerr << "[HTTP] Impossible d'initialiser libcurl.\n";
        return false;
    }

    // 1. Construire l'URL complète (ex: http://127.0.0.1:8000/messages)
    std::string url = "http://" + host_ + ":" + std::to_string(port_) + endpoint_;

    // 2. Sérialiser le message en JSON (utilise la fonction existante de MessageManager)
    std::string json_body = MessageManager::to_json(message);

    std::string response_body;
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
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(json_body.size()));

    // Timeouts (connexion + transfert global) pour ne pas bloquer DTN-Edge
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, timeout_seconds_);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds_);

    // Éviter les signaux sur environnement multi-thread
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    // Récupérer la réponse
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);

    // 5. Exécuter la requête HTTP
    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    // Nettoyer les ressources cURL
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    // 6. Vérifier les erreurs réseau / timeout
    if (res != CURLE_OK) {
        std::cerr << "[HTTP] Echec réseau/timeout : " << curl_easy_strerror(res) << "\n";
        return false;
    }

    // 7. Vérifier le code de statut HTTP (200 OK ou 201 Created uniquement)
    if (http_code != 200 && http_code != 201) {
        std::cerr << "[HTTP] Code HTTP refusé : " << http_code << "\n";
        return false;
    }

    // 8. Vérifier strictement le JSON de réponse : {"status":"ACK","id":"<id>"}
    std::string status;
    std::string id;

    if (json_string_field(response_body, "status", status) &&
        status == "ACK" &&
        json_string_field(response_body, "id", id) &&
        id == message.id) {
        return true;
    }

    std::cerr << "[HTTP] Réponse ACK invalide ou ID incorrect : " << response_body << "\n";
    return false;
}